#include "server/noise_selftest.h"
#include "core/fileio.h"
#include "core/hash.h"
#include "core/log.h"
#include "core/noise.h"
#include "core/noise_cdf.h"
#include "core/noise_eroder.h"
#include "core/noise_grad.h"
#include "platform/os_time.h"
#include "third_party/cJSON.h"
#include "world/terrain_shape.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const uint64_t TEST_SEED = 0x5EEDF00DULL;
static const double NS_PER_SECOND = 1e9;
static const double OCEAN_SHARE = 0.68;
static const double HOST_DX = 0.35;
static const double HOST_DZ = -0.2;

typedef enum {
  PRIM_SIMPLEX = 0,
  PRIM_FBM,
  PRIM_FBM_WARP,
  PRIM_RIDGED,
  PRIM_ERODER_ONE,
  PRIM_ERODER,
  PRIM_COUNT
} Primitive;

static const char *const PRIM_NAMES[PRIM_COUNT] = {
    "simplex 1 octave (64)",   "gradient fBm 5 oct",
    "gradient fBm 5 oct+warp", "gradient ridged 6 oct",
    "eroder 1 octave (64)",    "eroder 6 oct (512-16)"};

typedef struct {
  NoiseGradLayer Simplex;
  NoiseGradNoise Fbm;
  NoiseGradNoise FbmWarp;
  NoiseGradNoise Ridged;
  NoiseEroder EroderOne;
  NoiseEroder Eroder;
} Fixture;

static NoiseGradParams FbmParams(int64_t Wavelength, int Octaves, bool Ridged) {
  const double LACUNARITY = 2.0;
  const double GAIN = 0.5;
  NoiseGradParams Params = {
      .Main = {.Wavelength = Wavelength,
               .Octaves = Octaves,
               .Lacunarity = LACUNARITY,
               .Gain = GAIN,
               .Ridged = Ridged},
      .Warp = {.Wavelength = 1, .Octaves = 0, .Lacunarity = LACUNARITY,
               .Gain = GAIN, .Ridged = false},
      .WarpAmplitude = 0.0};
  return Params;
}

static void PrepareFixture(Fixture *Out, uint64_t Seed) {
  const int64_t SIMPLEX_PERIOD = 64;
  const int64_t FBM_WAVELENGTH = 1024;
  const int64_t RIDGED_WAVELENGTH = 512;
  const int64_t WARP_WAVELENGTH = 2048;
  const double WARP_AMPLITUDE = 256.0;
  enum { FBM_OCTAVES = 5, RIDGED_OCTAVES = 6, WARP_OCTAVES = 3 };

  NoiseGradParams Simplex = FbmParams(SIMPLEX_PERIOD, 1, false);
  NoiseGradPrepareLayer(&Out->Simplex, &Simplex.Main, Seed);
  NoiseGradParams Fbm = FbmParams(FBM_WAVELENGTH, FBM_OCTAVES, false);
  NoiseGradPrepare(&Out->Fbm, &Fbm, Seed);
  NoiseGradParams Warped = Fbm;
  Warped.Warp.Wavelength = WARP_WAVELENGTH;
  Warped.Warp.Octaves = WARP_OCTAVES;
  Warped.WarpAmplitude = WARP_AMPLITUDE;
  NoiseGradPrepare(&Out->FbmWarp, &Warped, Seed);
  NoiseGradParams Ridged = FbmParams(RIDGED_WAVELENGTH, RIDGED_OCTAVES, true);
  NoiseGradPrepare(&Out->Ridged, &Ridged, Seed);

  NoiseEroderParams One = NoiseEroderDefaults();
  One.MaxPeriod = SIMPLEX_PERIOD;
  One.MinPeriod = SIMPLEX_PERIOD;
  NoiseEroderPrepare(&Out->EroderOne, &One, Seed);
  NoiseEroderParams Full = NoiseEroderDefaults();
  NoiseEroderPrepare(&Out->Eroder, &Full, Seed);
}

static NoiseGrad FromEroder(NoiseEroderResult Result) {
  NoiseGrad Out = {Result.Delta, Result.Dx, Result.Dz};
  return Out;
}

static NoiseGrad SamplePrimitive(const Fixture *Fix, Primitive Prim, int64_t X,
                                 int64_t Z, double OffsetX, double OffsetZ) {
  switch (Prim) {
  case PRIM_SIMPLEX:
    return NoiseGradSampleLayer(&Fix->Simplex, X, Z, OffsetX, OffsetZ);
  case PRIM_FBM:
    return NoiseGradSample(&Fix->Fbm, X, Z, OffsetX, OffsetZ);
  case PRIM_FBM_WARP:
    return NoiseGradSample(&Fix->FbmWarp, X, Z, OffsetX, OffsetZ);
  case PRIM_RIDGED:
    return NoiseGradSample(&Fix->Ridged, X, Z, OffsetX, OffsetZ);
  case PRIM_ERODER_ONE:
    return FromEroder(NoiseEroderSample(&Fix->EroderOne, X, Z, OffsetX,
                                        OffsetZ, HOST_DX, HOST_DZ));
  case PRIM_ERODER:
  case PRIM_COUNT:
  default:
    return FromEroder(NoiseEroderSample(&Fix->Eroder, X, Z, OffsetX, OffsetZ,
                                        HOST_DX, HOST_DZ));
  }
}

// Output scale of a primitive: 1 for noise, the amplitude sum for erosion.
static double PrimitiveScale(const Fixture *Fix, Primitive Prim) {
  if (Prim == PRIM_ERODER_ONE) {
    return Fix->EroderOne.AmplitudeSum;
  }
  if (Prim == PRIM_ERODER) {
    return Fix->Eroder.AmplitudeSum;
  }
  return 1.0;
}

// Deterministic scatter: a position within +-Reach of Base and a sub-block
// offset, from a sample index.
static void ScatterPosition(int Index, int64_t BaseX, int64_t BaseZ,
                            int64_t Reach, int64_t *X, int64_t *Z,
                            double *OffsetX, double *OffsetZ) {
  const uint64_t STREAM = 0x5343415454ULL;
  const double UNIT = 1.0 / 4294967296.0;
  const unsigned int HIGH = 32U;
  const uint64_t MASK32 = 0xFFFFFFFFULL;
  uint64_t Width = (uint64_t)((Reach * 2) + 1);
  uint64_t HashX = NoiseLatticeHash(Index, 0, STREAM);
  uint64_t HashZ = NoiseLatticeHash(Index, 1, STREAM);
  *X = BaseX + (int64_t)((HashX & MASK32) % Width) - Reach;
  *Z = BaseZ + (int64_t)((HashZ & MASK32) % Width) - Reach;
  *OffsetX = (double)(HashX >> HIGH) * UNIT;
  *OffsetZ = (double)(HashZ >> HIGH) * UNIT;
}

// ---------------------------------------------------------------------------
// Known answers
// ---------------------------------------------------------------------------

enum { KAT_POSITIONS = 6 };

typedef struct {
  int64_t X;
  int64_t Z;
  double OffsetX;
  double OffsetZ;
} KatPosition;

static const KatPosition KAT_AT[KAT_POSITIONS] = {
    {0, 0, 0.0, 0.0},
    {12345, -6789, 0.25, 0.75},
    {1000000, -1000000, 0.5, 0.5},
    {-1000000, 1000000, 0.125, 0.875},
    {30000000, -30000000, 0.5, 0.25},
    {-30000000, 29999999, 0.75, 0.5}};

// {value, d/dx, d/dz} per primitive and position, pinned bit for bit: any
// platform, compiler or code drift changes at least one.
static const double KAT_EXPECTED[PRIM_COUNT][KAT_POSITIONS][3] = {
    {
        {0x1.7a72e4f24d39fp-3,
         0x1.ac84245b6956ap-5,
         -0x1.436e61df3497cp-5},
        {0x1.d050271a64dc3p-1,
         0x1.82fefd1f498a9p-12,
         -0x1.c6aec73e2b6bdp-7},
        {0x1.1345b28b2b6fdp-1,
         0x1.50f840fba3c34p-5,
         -0x1.0808b9d7a183fp-4},
        {0x1.3ed362e197e28p-1,
         -0x1.983986091fc42p-9,
         -0x1.2c84e41615043p-7},
        {-0x1.bd07cac1cbf77p-1,
         0x1.7ad50a138f42ep-7,
         -0x1.ca6f76a3fdde1p-7},
        {0x1.76e0a3ea550b7p-5,
         -0x1.a799804785fc2p-5,
         0x1.168f26a2e078ep-5}
    },
    {
        {0x1.0847c67857a0fp-1,
         -0x1.cfcce43f3b6c3p-9,
         -0x1.0f0cfa050a4cp-8},
        {-0x1.3bff8f0bc23e3p-1,
         -0x1.5fd31094ba6fcp-13,
         -0x1.c161bfa0b586ap-9},
        {-0x1.10882de80769cp-2,
         0x1.035d9287e46cp-11,
         0x1.babcd3c7cd10cp-10},
        {0x1.2a2b4014b4af9p-7,
         0x1.7a498379e867cp-12,
         -0x1.650736a36c3b4p-11},
        {-0x1.8a8b454e0b80dp-4,
         0x1.b43c8f3cbc551p-10,
         0x1.4fcad5770b4c5p-9},
        {0x1.571481bbbdfc4p-3,
         -0x1.2be55daa1dbfp-8,
         -0x1.4be33854534a4p-12}
    },
    {
        {0x1.575a1d8293534p-1,
         0x1.e7b1b234dceecp-9,
         0x1.fe5ceff7ec084p-14},
        {-0x1.2590837ff986cp-1,
         0x1.007d5066b827fp-9,
         0x1.5851d5efdc782p-10},
        {-0x1.cd0f4f7d5a6d7p-3,
         0x1.d2b97151f6e2ep-9,
         0x1.187892808f8ccp-9},
        {0x1.7f581209af144p-5,
         -0x1.771108a056a4ap-12,
         0x1.4d6cf1512616cp-10},
        {-0x1.07d62f2245b6ap-2,
         0x1.0aef429530d7p-9,
         0x1.93728d161e1d9p-9},
        {-0x1.7fb11c6cefab4p-2,
         -0x1.9cc099713dfe2p-10,
         -0x1.0f72234d5eb36p-8}
    },
    {
        {0x1.883f3703877c3p-1,
         0x1.5143285255e5ap-9,
         0x1.2c4852df9019ap-10},
        {0x1.e0da53827b953p-4,
         -0x1.eeec1fc2926f1p-8,
         0x1.632a3c6022232p-8},
        {-0x1.887a010173abep-4,
         -0x1.f45761c665a82p-8,
         0x1.0079fd08d244dp-8},
        {-0x1.04cc3208e1b72p-5,
         -0x1.aca939bd41508p-8,
         -0x1.eed760e288214p-7},
        {-0x1.6674ff47e90b1p-2,
         -0x1.5876c0e4473dep-7,
         0x1.fd214baec4f01p-9},
        {0x1.8a1c17464b827p-3,
         0x1.e39a3d155d6c9p-8,
         -0x1.27e5476bfddf1p-8}
    },
    {
        {-0x1.61f2074acb7e8p+4,
         -0x1.d1a2ac2de80bap-3,
         -0x1.976e56a82b0a3p-2},
        {-0x1.2770362dcd0aep+3,
         0x1.5ac063de3a582p-1,
         0x1.69c9c79c7ddc1p+0},
        {0x1.4f56e9b26175bp+3,
         -0x1.f65590de108ebp-1,
         -0x1.b5687b83a1e0ep+0},
        {0x1.46653d86b4cfep+3,
         -0x1.f998188e15a93p-1,
         -0x1.bb6349a678d28p+0},
        {-0x1.749fb1bddc522p+2,
         0x1.116423b8d5694p+0,
         0x1.df00677ad84f1p+0},
        {-0x1.bc46d3dfc5e5dp+2,
         0x1.0cf19f224363cp+0,
         0x1.d161c59dc5506p+0}
    },
    {
        {-0x1.7c5d827754e7dp+4,
         0x1.a19cb6342680cp-7,
         -0x1.b8250151da153p-7},
        {0x1.216cdf7bbacaap+2,
         -0x1.4d36a0a23a9dcp-3,
         -0x1.f6ef2d4863c7cp-4},
        {-0x1.45f00d6ce668bp+4,
         0x1.3b2105ae17b6p-10,
         -0x1.ab9664fc86157p-5},
        {-0x1.647e4e7c6ffdp+4,
         0x1.0a3c91b4048efp-4,
         0x1.42179c9558e2dp-3},
        {-0x1.1e98d1b4ca851p+4,
         0x1.dbabb30b4e661p-6,
         0x1.cb7c8d976133cp-3},
        {-0x1.f75f4962cd32p+2,
         -0x1.251a026f2c239p-6,
         -0x1.2527b26abf2adp-4}
    }
};

static bool CheckKnownAnswers(const Fixture *Fix) {
  bool Passed = true;
  for (int Prim = 0; Prim < PRIM_COUNT; Prim++) {
    for (int Pos = 0; Pos < KAT_POSITIONS; Pos++) {
      const KatPosition *At = &KAT_AT[Pos];
      NoiseGrad Got = SamplePrimitive(Fix, (Primitive)Prim, At->X, At->Z,
                                      At->OffsetX, At->OffsetZ);
      const double *Want = KAT_EXPECTED[Prim][Pos];
      if (Got.Value != Want[0] || Got.Dx != Want[1] || Got.Dz != Want[2]) {
        LogError("NOISE_TEST: FAIL known answer %s at (%lld, %lld): got "
                 "{%a, %a, %a}",
                 PRIM_NAMES[Prim], (long long)At->X, (long long)At->Z,
                 Got.Value, Got.Dx, Got.Dz);
        Passed = false;
      }
    }
  }
  if (Passed) {
    LogInfo("NOISE_TEST: ok %d known answers match bit for bit",
            PRIM_COUNT * KAT_POSITIONS);
    return true;
  }
  // The whole table, in initializer order, for re-pinning after an intended
  // change.
  for (int Prim = 0; Prim < PRIM_COUNT; Prim++) {
    for (int Pos = 0; Pos < KAT_POSITIONS; Pos++) {
      const KatPosition *At = &KAT_AT[Pos];
      NoiseGrad Got = SamplePrimitive(Fix, (Primitive)Prim, At->X, At->Z,
                                      At->OffsetX, At->OffsetZ);
      LogInfo("NOISE_TEST: known answer table {%a, %a, %a}", Got.Value,
              Got.Dx, Got.Dz);
    }
  }
  return false;
}

// ---------------------------------------------------------------------------
// Determinism
// ---------------------------------------------------------------------------

static bool GradEqual(NoiseGrad Left, NoiseGrad Right) {
  return Left.Value == Right.Value && Left.Dx == Right.Dx &&
         Left.Dz == Right.Dz;
}

static NoiseFieldDesc GradientDesc(void) {
  const int WAVELENGTH = 4096;
  const int OCTAVES = 5;
  const float WARP_AMPLITUDE = 1024.0F;
  const int WARP_WAVELENGTH = 8192;
  const int WARP_OCTAVES = 3;
  NoiseFieldDesc Desc = NoiseDefaultDesc();
  Desc.Kind = NOISE_KIND_GRADIENT;
  Desc.Octaves = OCTAVES;
  Desc.Wavelength = WAVELENGTH;
  Desc.Warp.Amplitude = WARP_AMPLITUDE;
  Desc.Warp.Wavelength = WARP_WAVELENGTH;
  Desc.Warp.Octaves = WARP_OCTAVES;
  return Desc;
}

static NoiseFieldDesc FnlWarpDesc(void) {
  const float FREQUENCY = 0.004F;
  const int OCTAVES = 4;
  const float WARP_AMPLITUDE = 40.0F;
  const float WARP_FREQUENCY = 0.01F;
  const int WARP_OCTAVES = 2;
  NoiseFieldDesc Desc = NoiseDefaultDesc();
  Desc.Frequency = FREQUENCY;
  Desc.Octaves = OCTAVES;
  Desc.Warp.Amplitude = WARP_AMPLITUDE;
  Desc.Warp.Frequency = WARP_FREQUENCY;
  Desc.Warp.Octaves = WARP_OCTAVES;
  return Desc;
}

static const uint64_t GRADIENT_FIELD_SALT = 0x4752414446ULL;
static const uint64_t FNL_WARP_FIELD_SALT = 0x464E4C5746ULL;
static NoiseField SGradientField = NOISE_FIELD_INVALID;
static NoiseField SFnlWarpField = NOISE_FIELD_INVALID;

static bool CheckFixtureDeterminism(const Fixture *Fix) {
  enum { SAMPLES = 2048 };
  const int64_t REACH = 5000000;
  static Fixture SAgain;
  PrepareFixture(&SAgain, TEST_SEED);
  for (int Prim = 0; Prim < PRIM_COUNT; Prim++) {
    for (int Index = 0; Index < SAMPLES; Index++) {
      int64_t X = 0;
      int64_t Z = 0;
      double OffsetX = 0.0;
      double OffsetZ = 0.0;
      ScatterPosition(Index, 0, 0, REACH, &X, &Z, &OffsetX, &OffsetZ);
      NoiseGrad First = SamplePrimitive(Fix, (Primitive)Prim, X, Z, OffsetX,
                                        OffsetZ);
      NoiseGrad Second = SamplePrimitive(&SAgain, (Primitive)Prim, X, Z,
                                         OffsetX, OffsetZ);
      if (!GradEqual(First, Second)) {
        LogError("NOISE_TEST: FAIL %s differs between two preparations of "
                 "the same seed at (%lld, %lld)",
                 PRIM_NAMES[Prim], (long long)X, (long long)Z);
        return false;
      }
    }
  }
  LogInfo("NOISE_TEST: ok every primitive repeats bit for bit across "
          "preparations (%d samples each)",
          SAMPLES);
  return true;
}

// The field table must sample exactly what the toolkit gives for the seed it
// derives, and FastNoiseLite warp must actually move the samples.
static bool CheckFieldTable(void) {
  enum { SAMPLES = 1024 };
  const int64_t REACH = 100000;
  NoiseFieldDesc Gradient = GradientDesc();
  NoiseFieldDesc FnlWarp = FnlWarpDesc();
  if (!NoiseFieldDefine(&SGradientField, &Gradient, GRADIENT_FIELD_SALT) ||
      !NoiseFieldDefine(&SFnlWarpField, &FnlWarp, FNL_WARP_FIELD_SALT)) {
    LogError("NOISE_TEST: FAIL the noise field table is full");
    return false;
  }
  static NoiseGradNoise SDirect;
  NoiseGradParams Params = NoiseGradParamsFromDesc(&Gradient);
  NoiseGradPrepare(&SDirect, &Params, SplitMix64(TEST_SEED ^ GRADIENT_FIELD_SALT));

  NoiseFieldDesc Unwarped = FnlWarp;
  Unwarped.Warp.Amplitude = 0.0F;
  int64_t PositionsX[SAMPLES];
  int64_t PositionsZ[SAMPLES];
  double Warped[SAMPLES];
  double Plain[SAMPLES];
  for (int Index = 0; Index < SAMPLES; Index++) {
    double OffsetX = 0.0;
    double OffsetZ = 0.0;
    ScatterPosition(Index, 0, 0, REACH, &PositionsX[Index], &PositionsZ[Index],
                    &OffsetX, &OffsetZ);
    NoiseGrad Table = NoiseSampleGrad2D(SGradientField, TEST_SEED,
                                        PositionsX[Index], PositionsZ[Index],
                                        OffsetX, OffsetZ);
    NoiseGrad Direct = NoiseGradSample(&SDirect, PositionsX[Index],
                                       PositionsZ[Index], OffsetX, OffsetZ);
    if (!GradEqual(Table, Direct)) {
      LogError("NOISE_TEST: FAIL a gradient field samples differently from "
               "the toolkit at its derived seed");
      return false;
    }
  }
  if (!NoiseSampleDescBatch(&FnlWarp, FNL_WARP_FIELD_SALT, TEST_SEED, SAMPLES,
                            PositionsX, PositionsZ, Warped) ||
      !NoiseSampleDescBatch(&Unwarped, FNL_WARP_FIELD_SALT, TEST_SEED, SAMPLES,
                            PositionsX, PositionsZ, Plain)) {
    LogError("NOISE_TEST: FAIL out of memory sampling a description");
    return false;
  }
  int Moved = 0;
  for (int Index = 0; Index < SAMPLES; Index++) {
    float Table = NoiseSample2D(SFnlWarpField, TEST_SEED,
                                (float)PositionsX[Index],
                                (float)PositionsZ[Index]);
    if ((double)Table != Warped[Index]) {
      LogError("NOISE_TEST: FAIL a warped FastNoiseLite field samples "
               "differently from its description");
      return false;
    }
    Moved += (Warped[Index] != Plain[Index]) ? 1 : 0;
  }
  // Warp of 40 blocks over a 250-block field moves essentially every sample.
  const int MOVED_TENTHS = 9;
  const int TENTHS = 10;
  if (Moved * TENTHS < SAMPLES * MOVED_TENTHS) {
    LogError("NOISE_TEST: FAIL FastNoiseLite warp changed only %d of %d "
             "samples",
             Moved, SAMPLES);
    return false;
  }
  LogInfo("NOISE_TEST: ok field table matches the toolkit (%d samples) and "
          "FastNoiseLite warp moves %d of %d samples",
          SAMPLES, Moved, SAMPLES);
  return true;
}

// ---------------------------------------------------------------------------
// Gradients
// ---------------------------------------------------------------------------

typedef struct {
  double MaxError;
  double MedianError;
  int Failures;
} GradientStats;

static int CompareDoubles(const void *Left, const void *Right) {
  double A = *(const double *)Left;
  double B = *(const double *)Right;
  return (A > B) - (A < B);
}

// Analytic against central differences of step 1e-3 blocks, relative to the
// larger magnitude (floored so a vanishing gradient compares absolutely).
static GradientStats MeasureGradients(const Fixture *Fix, Primitive Prim,
                                      int64_t Base, double Tolerance) {
  enum { SAMPLES = 3000 };
  const double STEP = 1e-3;
  const int64_t REACH = 100000;
  static double SErrors[SAMPLES];
  const double FLOOR_SHARE = 1e-4;
  const double STENCIL = 2.0 * STEP;
  double Floor = FLOOR_SHARE * PrimitiveScale(Fix, Prim);
  GradientStats Stats = {0.0, 0.0, 0};
  for (int Index = 0; Index < SAMPLES; Index++) {
    int64_t X = 0;
    int64_t Z = 0;
    double OffsetX = 0.0;
    double OffsetZ = 0.0;
    ScatterPosition(Index, Base, -Base, REACH, &X, &Z, &OffsetX, &OffsetZ);
    NoiseGrad At = SamplePrimitive(Fix, Prim, X, Z, OffsetX, OffsetZ);
    double NumericX =
        (SamplePrimitive(Fix, Prim, X, Z, OffsetX + STEP, OffsetZ).Value -
         SamplePrimitive(Fix, Prim, X, Z, OffsetX - STEP, OffsetZ).Value) /
        STENCIL;
    double NumericZ =
        (SamplePrimitive(Fix, Prim, X, Z, OffsetX, OffsetZ + STEP).Value -
         SamplePrimitive(Fix, Prim, X, Z, OffsetX, OffsetZ - STEP).Value) /
        STENCIL;
    double Difference = hypot(At.Dx - NumericX, At.Dz - NumericZ);
    double Magnitude = fmax(hypot(At.Dx, At.Dz), hypot(NumericX, NumericZ));
    double Error = Difference / fmax(Magnitude, Floor);
    SErrors[Index] = Error;
    Stats.MaxError = fmax(Stats.MaxError, Error);
    Stats.Failures += (Error >= Tolerance) ? 1 : 0;
  }
  qsort(SErrors, SAMPLES, sizeof(double), CompareDoubles);
  Stats.MedianError = SErrors[SAMPLES / 2];
  return Stats;
}

static bool CheckGradients(const Fixture *Fix) {
  const double TOLERANCE = 1e-3;
  // Ridged octaves are not differentiable on their crests; a sample whose
  // difference stencil straddles one may fail.
  const int RIDGED_ALLOWED = 6;
  const int64_t BASES[2] = {0, 30000000};
  for (int BaseIndex = 0; BaseIndex < 2; BaseIndex++) {
    for (int Prim = 0; Prim <= PRIM_ERODER_ONE; Prim++) {
      GradientStats Stats = MeasureGradients(Fix, (Primitive)Prim,
                                             BASES[BaseIndex], TOLERANCE);
      int Allowed = (Prim == PRIM_RIDGED) ? RIDGED_ALLOWED : 0;
      if (Stats.Failures > Allowed) {
        LogError("NOISE_TEST: FAIL %s gradient at base %lld: %d samples "
                 "above relative error %.0e (max %.3e)",
                 PRIM_NAMES[Prim], (long long)BASES[BaseIndex],
                 Stats.Failures, TOLERANCE, Stats.MaxError);
        return false;
      }
      LogInfo("NOISE_TEST: ok %s gradient at base %lld: median %.2e, max "
              "%.2e, %d crest samples",
              PRIM_NAMES[Prim], (long long)BASES[BaseIndex],
              Stats.MedianError, Stats.MaxError, Stats.Failures);
    }
  }
  // The full eroder's gradient freezes each octave's direction and mask, so it
  // is reported, not held to the analytic tolerance.
  GradientStats Eroder = MeasureGradients(Fix, PRIM_ERODER, 0, TOLERANCE);
  LogInfo("NOISE_TEST: info %s frozen-direction gradient: median relative "
          "error %.2e, max %.2e",
          PRIM_NAMES[PRIM_ERODER], Eroder.MedianError, Eroder.MaxError);
  return true;
}

// ---------------------------------------------------------------------------
// Bounds
// ---------------------------------------------------------------------------

static bool CheckSinCos(void) {
  enum { SAMPLES = 100000 };
  const double SPAN = 50.0;
  const double HALF_SPAN = SPAN / 2.0;
  const double TOLERANCE = 1e-14;
  const double TWO_PI = 6.283185307179586;
  double MaxError = 0.0;
  for (int Index = 0; Index < SAMPLES; Index++) {
    double Turns = (((double)Index / SAMPLES) * SPAN) - HALF_SPAN;
    double Sin = 0.0;
    double Cos = 0.0;
    NoiseSinCosTurns(Turns, &Sin, &Cos);
    // Reduced to one turn first: Turns * 2 pi itself would round by ~1e-14.
    double Angle = (Turns - floor(Turns)) * TWO_PI;
    MaxError = fmax(MaxError, fmax(fabs(Sin - sin(Angle)), fabs(Cos - cos(Angle))));
  }
  // libm is only the reference here; the toolkit never calls it.
  if (MaxError > TOLERANCE) {
    LogError("NOISE_TEST: FAIL polynomial sine is off libm by %.3e", MaxError);
    return false;
  }
  LogInfo("NOISE_TEST: ok polynomial sine within %.2e of libm", MaxError);
  return true;
}

static bool CheckBounds(const Fixture *Fix) {
  enum { SAMPLES = 50000 };
  const int64_t REACH = 10000000;
  const double MIN_SIMPLEX_PEAK = 0.8;
  for (int Prim = 0; Prim < PRIM_COUNT; Prim++) {
    double Limit = PrimitiveScale(Fix, (Primitive)Prim);
    double Peak = 0.0;
    for (int Index = 0; Index < SAMPLES; Index++) {
      int64_t X = 0;
      int64_t Z = 0;
      double OffsetX = 0.0;
      double OffsetZ = 0.0;
      ScatterPosition(Index, 0, 0, REACH, &X, &Z, &OffsetX, &OffsetZ);
      NoiseGrad Sample = SamplePrimitive(Fix, (Primitive)Prim, X, Z, OffsetX,
                                         OffsetZ);
      if (!isfinite(Sample.Value) || !isfinite(Sample.Dx) ||
          !isfinite(Sample.Dz)) {
        LogError("NOISE_TEST: FAIL %s is not finite at (%lld, %lld)",
                 PRIM_NAMES[Prim], (long long)X, (long long)Z);
        return false;
      }
      Peak = fmax(Peak, fabs(Sample.Value));
    }
    if (Peak > Limit) {
      LogError("NOISE_TEST: FAIL %s reaches %.6f, bound %.6f",
               PRIM_NAMES[Prim], Peak, Limit);
      return false;
    }
    if (Prim == PRIM_SIMPLEX && Peak < MIN_SIMPLEX_PEAK) {
      LogError("NOISE_TEST: FAIL single-octave simplex peaks at %.4f; the "
               "normalization wastes range",
               Peak);
      return false;
    }
    LogInfo("NOISE_TEST: ok %s peak |value| %.4f within %.4f",
            PRIM_NAMES[Prim], Peak, Limit);
  }
  return true;
}

// ---------------------------------------------------------------------------
// Precision
// ---------------------------------------------------------------------------

// Moving a whole block between the integer and the offset part must not change
// the sample: the lattice split is exact.
static bool CheckSplitIdentity(const Fixture *Fix, int64_t BaseX,
                               int64_t BaseZ) {
  enum { SAMPLES = 256 };
  const double TOLERANCE = 1e-10;
  const int64_t REACH = 1000;
  for (int Prim = 0; Prim < PRIM_COUNT; Prim++) {
    double Limit = TOLERANCE * PrimitiveScale(Fix, (Primitive)Prim);
    for (int Index = 0; Index < SAMPLES; Index++) {
      int64_t X = 0;
      int64_t Z = 0;
      double OffsetX = 0.0;
      double OffsetZ = 0.0;
      ScatterPosition(Index, BaseX, BaseZ, REACH, &X, &Z, &OffsetX, &OffsetZ);
      NoiseGrad Left = SamplePrimitive(Fix, (Primitive)Prim, X, Z,
                                       OffsetX + 1.0, OffsetZ - 1.0);
      NoiseGrad Right = SamplePrimitive(Fix, (Primitive)Prim, X + 1, Z - 1,
                                        OffsetX, OffsetZ);
      if (fabs(Left.Value - Right.Value) > Limit ||
          fabs(Left.Dx - Right.Dx) > Limit || fabs(Left.Dz - Right.Dz) > Limit) {
        LogError("NOISE_TEST: FAIL %s depends on how (%lld, %lld) is split "
                 "into block and offset (%.3e)",
                 PRIM_NAMES[Prim], (long long)X, (long long)Z,
                 fabs(Left.Value - Right.Value));
        return false;
      }
    }
  }
  return true;
}

// Largest change per block the full eroder can make: per octave, the blend
// weights' slope (at most 3 per cell) plus the stripe slope (2 pi per cell).
static double EroderLipschitz(const NoiseEroder *Eroder) {
  const double PER_CELL = 3.0 + 6.283185307179586;
  double Bound = 0.0;
  for (int Index = 0; Index < Eroder->Count; Index++) {
    Bound += fabs(Eroder->Octaves[Index].Amplitude) * PER_CELL /
             (double)Eroder->Octaves[Index].Period;
  }
  return Bound;
}

// Walks 1/64-block steps across 32 blocks. Smooth primitives must follow their
// own gradient (trapezoid rule); crest-bearing ones (ridged, the full eroder)
// must stay within their slope bound. A float-precision lattice would jump by
// whole blocks here.
static bool CheckWalk(const Fixture *Fix, Primitive Prim, int64_t BaseX,
                      int64_t BaseZ, bool AlongX) {
  enum { STEPS_PER_BLOCK = 64, BLOCKS = 32 };
  const double STEP = 1.0 / STEPS_PER_BLOCK;
  const double HALF_STEP = STEP / 2.0;
  const double SMOOTH_TOLERANCE = 1e-6;
  const double SLOPE_SLACK = 1.05;
  const double ABSOLUTE_SLACK = 1e-5;
  double Scale = PrimitiveScale(Fix, Prim);
  NoiseGrad Previous = SamplePrimitive(Fix, Prim, BaseX, BaseZ, 0.0, 0.0);
  for (int Step = 1; Step <= STEPS_PER_BLOCK * BLOCKS; Step++) {
    int64_t Whole = Step / STEPS_PER_BLOCK;
    double Part = (double)(Step % STEPS_PER_BLOCK) * STEP;
    NoiseGrad Next =
        AlongX ? SamplePrimitive(Fix, Prim, BaseX + Whole, BaseZ, Part, 0.0)
               : SamplePrimitive(Fix, Prim, BaseX, BaseZ + Whole, 0.0, Part);
    double Change = Next.Value - Previous.Value;
    double SlopeA = AlongX ? Previous.Dx : Previous.Dz;
    double SlopeB = AlongX ? Next.Dx : Next.Dz;
    bool Ok = true;
    if (Prim == PRIM_ERODER) {
      Ok = fabs(Change) <= (EroderLipschitz(&Fix->Eroder) * STEP) +
                               (ABSOLUTE_SLACK * Scale);
    } else if (Prim == PRIM_RIDGED) {
      Ok = fabs(Change) <=
           (SLOPE_SLACK * STEP * fmax(fabs(SlopeA), fabs(SlopeB))) +
               ABSOLUTE_SLACK;
    } else {
      Ok = fabs(Change - (HALF_STEP * (SlopeA + SlopeB))) <=
           SMOOTH_TOLERANCE * Scale;
    }
    if (!Ok) {
      LogError("NOISE_TEST: FAIL %s steps by %.3e near (%lld, %lld) along %s",
               PRIM_NAMES[Prim], Change, (long long)BaseX, (long long)BaseZ,
               AlongX ? "X" : "Z");
      return false;
    }
    Previous = Next;
  }
  return true;
}

static bool CheckPrecision(const Fixture *Fix) {
  const int64_t BASES[] = {1000000, -1000000, 30000000, -30000000};
  enum { BASE_COUNT = sizeof(BASES) / sizeof(BASES[0]) };
  for (int Index = 0; Index < BASE_COUNT; Index++) {
    int64_t BaseX = BASES[Index];
    int64_t BaseZ = BASES[(Index + 1) % BASE_COUNT];
    if (!CheckSplitIdentity(Fix, BaseX, BaseZ)) {
      return false;
    }
    for (int Prim = 0; Prim < PRIM_COUNT; Prim++) {
      if (!CheckWalk(Fix, (Primitive)Prim, BaseX, BaseZ, true) ||
          !CheckWalk(Fix, (Primitive)Prim, BaseX, BaseZ, false)) {
        return false;
      }
    }
  }
  LogInfo("NOISE_TEST: ok exact block/offset split and step-free 1/64-block "
          "walks at +-1e6 and +-3e7 for every primitive");
  return true;
}

bool RunNoiseChecks(void) {
  static Fixture SFixture;
  PrepareFixture(&SFixture, TEST_SEED);
  return CheckKnownAnswers(&SFixture) && CheckFixtureDeterminism(&SFixture) &&
         CheckFieldTable() && CheckGradients(&SFixture) && CheckSinCos() &&
         CheckBounds(&SFixture) && CheckPrecision(&SFixture);
}

// ---------------------------------------------------------------------------
// CDF table
// ---------------------------------------------------------------------------

static bool TablesEqual(const NoiseCdfTable *Left, const NoiseCdfTable *Right) {
  if (Left->SourceHash != Right->SourceHash) {
    return false;
  }
  for (int Bin = 0; Bin <= NOISE_CDF_BINS; Bin++) {
    if (Left->Quantiles[Bin] != Right->Quantiles[Bin]) {
      return false;
    }
  }
  return true;
}

// Fresh seeds, never seen by the builder, mapped through the table must come
// out uniform: Kolmogorov-Smirnov distance and the share under the 0.68
// quantile.
static bool CheckFreshUniform(const NoiseCdfTable *Table,
                              const NoiseFieldDesc *Desc,
                              const NoiseCdfSampling *Built) {
  enum { FRESH_SEEDS = 16, FRESH_SEED_BASE = 1000 };
  const double MAX_KS = 0.02;
  const double SHARE = OCEAN_SHARE;
  const double MAX_SHARE_ERROR = 0.01;
  NoiseCdfSampling Fresh = *Built;
  Fresh.FirstSeed = Built->FirstSeed + FRESH_SEED_BASE;
  size_t PerSeed = (size_t)Fresh.SamplesPerSeed;
  size_t Total = PerSeed * FRESH_SEEDS;
  double *Uniform = (double *)malloc(Total * sizeof(double));
  int64_t *X = (int64_t *)malloc(PerSeed * sizeof(int64_t));
  int64_t *Z = (int64_t *)malloc(PerSeed * sizeof(int64_t));
  double *Values = (double *)malloc(PerSeed * sizeof(double));
  bool Ok = Uniform != NULL && X != NULL && Z != NULL && Values != NULL;
  double Threshold = NoiseCdfQuantile(Table, SHARE);
  size_t Below = 0;
  for (int Seed = 0; Ok && Seed < FRESH_SEEDS; Seed++) {
    uint64_t SeedValue = Fresh.FirstSeed + (uint64_t)Seed;
    for (size_t Index = 0; Index < PerSeed; Index++) {
      NoiseCdfSamplePosition(&Fresh, SeedValue, (int)Index, &X[Index],
                             &Z[Index]);
    }
    Ok = NoiseSampleDescBatch(Desc, 0, SeedValue, (int)PerSeed, X, Z, Values);
    for (size_t Index = 0; Ok && Index < PerSeed; Index++) {
      Uniform[((size_t)Seed * PerSeed) + Index] =
          NoiseCdfToUniform(Table, Values[Index]);
      Below += (Values[Index] < Threshold) ? 1U : 0U;
    }
  }
  double Distance = 0.0;
  if (Ok) {
    qsort(Uniform, Total, sizeof(double), CompareDoubles);
    for (size_t Index = 0; Index < Total; Index++) {
      double Low = (double)Index / (double)Total;
      double High = (double)(Index + 1) / (double)Total;
      Distance = fmax(Distance, fmax(fabs(Uniform[Index] - Low),
                                     fabs(High - Uniform[Index])));
    }
  }
  free(Uniform);
  free(X);
  free(Z);
  free(Values);
  if (!Ok) {
    LogError("NOISE_TEST: FAIL out of memory checking fresh CDF samples");
    return false;
  }
  double Share = (double)Below / (double)Total;
  if (Distance > MAX_KS || fabs(Share - SHARE) > MAX_SHARE_ERROR) {
    LogError("NOISE_TEST: FAIL fresh samples through the CDF table: KS %.4f "
             "(max %.2f), share under q(%.2f) = %.4f",
             Distance, MAX_KS, SHARE, Share);
    return false;
  }
  LogInfo("NOISE_TEST: ok %zu fresh samples through the CDF table: KS %.4f, "
          "share under q(%.2f) = %.4f",
          Total, Distance, SHARE, Share);
  return true;
}

static bool CheckCdfTable(void) {
  const char *const PATH = "noise_cdf_selftest.json";
  enum { SEEDS = 24, SAMPLES_PER_SEED = 8192 };
  const int64_t SPAN = 2000000;
  const float CHANGED_GAIN = 0.55F;
  NoiseFieldDesc Desc = GradientDesc();
  NoiseCdfSampling Sampling = {.FirstSeed = TEST_SEED,
                               .Seeds = SEEDS,
                               .SamplesPerSeed = SAMPLES_PER_SEED,
                               .Span = SPAN};
  NoiseCdfTable Built;
  NoiseCdfTable Loaded;
  if (!NoiseCdfBuild(&Built, &Desc, &Sampling) ||
      !NoiseCdfWriteJson(&Built, &Desc, PATH) ||
      !NoiseCdfReadJson(&Loaded, &Desc, PATH) || !TablesEqual(&Built, &Loaded)) {
    LogError("NOISE_TEST: FAIL CDF table did not survive build, write and "
             "read unchanged");
    (void)remove(PATH);
    return false;
  }
  NoiseFieldDesc Changed = Desc;
  Changed.Gain = CHANGED_GAIN;
  LogInfo("NOISE_TEST: reading the table for a changed field; one source "
          "mismatch error is expected next");
  bool Rejected = !NoiseCdfReadJson(&Loaded, &Changed, PATH);
  (void)remove(PATH);
  if (!Rejected) {
    LogError("NOISE_TEST: FAIL a CDF table loaded for a different field");
    return false;
  }
  LogInfo("NOISE_TEST: ok CDF table round-trips through JSON and rejects a "
          "changed field (q0.68 = %.5f)",
          NoiseCdfQuantile(&Built, OCEAN_SHARE));
  return CheckFreshUniform(&Built, &Desc, &Sampling);
}

// ---------------------------------------------------------------------------
// Bench
// ---------------------------------------------------------------------------

static volatile double GBenchSink;

static double BenchPrimitive(const Fixture *Fix, Primitive Prim, int Samples) {
  const int64_t STRIDE = 7919;
  const double OFFSET_STEP = 1.0 / 64.0;
  enum { OFFSET_STEPS = 64 };
  double Sum = 0.0;
  double Start = OsGetTimeSeconds();
  for (int Index = 0; Index < Samples; Index++) {
    int64_t X = (int64_t)Index * STRIDE;
    int64_t Z = -(int64_t)Index * 3;
    double Offset = (double)(Index % OFFSET_STEPS) * OFFSET_STEP;
    NoiseGrad Sample = SamplePrimitive(Fix, Prim, X, Z, Offset, Offset);
    Sum += Sample.Value + Sample.Dx;
  }
  double Elapsed = OsGetTimeSeconds() - Start;
  GBenchSink = Sum;
  return Elapsed * NS_PER_SECOND / (double)Samples;
}

static double BenchFnl(int Samples) {
  enum { BATCH = 4096, OCTAVES = 5 };
  const float FREQUENCY = 0.001F;
  const int64_t STRIDE = 7919;
  NoiseFieldDesc Desc = NoiseDefaultDesc();
  Desc.Octaves = OCTAVES;
  Desc.Frequency = FREQUENCY;
  static int64_t SX[BATCH];
  static int64_t SZ[BATCH];
  static double SOut[BATCH];
  for (int Index = 0; Index < BATCH; Index++) {
    SX[Index] = (int64_t)Index * STRIDE;
    SZ[Index] = -(int64_t)Index * 3;
  }
  int Batches = Samples / BATCH;
  double Sum = 0.0;
  double Start = OsGetTimeSeconds();
  for (int Batch = 0; Batch < Batches; Batch++) {
    (void)NoiseSampleDescBatch(&Desc, 0, TEST_SEED + (uint64_t)Batch, BATCH, SX,
                               SZ, SOut);
    Sum += SOut[Batch % BATCH];
  }
  double Elapsed = OsGetTimeSeconds() - Start;
  GBenchSink = Sum;
  return Elapsed * NS_PER_SECOND / (double)(Batches * BATCH);
}

static double BenchCdfLookup(int Samples) {
  const double RANGE = 2.0;
  const double STEP = 0.618033988749895;
  NoiseCdfTable Table;
  for (int Bin = 0; Bin <= NOISE_CDF_BINS; Bin++) {
    Table.Quantiles[Bin] = ((RANGE * Bin) / NOISE_CDF_BINS) - 1.0;
  }
  double Value = 0.0;
  double Sum = 0.0;
  double Start = OsGetTimeSeconds();
  for (int Index = 0; Index < Samples; Index++) {
    Value += STEP;
    if (Value > 1.0) {
      Value -= RANGE;
    }
    Sum += NoiseCdfToUniform(&Table, Value);
  }
  double Elapsed = OsGetTimeSeconds() - Start;
  GBenchSink = Sum;
  return Elapsed * NS_PER_SECOND / (double)Samples;
}

static void RunBench(const Fixture *Fix) {
  const int SAMPLES = 400000;
  const int CDF_SAMPLES = 4000000;
  LogInfo("NOISE_BENCH: %-32s %8.1f ns/sample", "FNL OpenSimplex2 fBm 5 oct",
          BenchFnl(SAMPLES));
  for (int Prim = 0; Prim < PRIM_COUNT; Prim++) {
    LogInfo("NOISE_BENCH: %-32s %8.1f ns/sample", PRIM_NAMES[Prim],
            BenchPrimitive(Fix, (Primitive)Prim, SAMPLES));
  }
  LogInfo("NOISE_BENCH: %-32s %8.1f ns/sample", "CDF lookup (256 bins)",
          BenchCdfLookup(CDF_SAMPLES));
}

bool RunNoiseSelfTest(void) {
  enum { PREPARED_SAMPLES = 512 };
  if (!RunNoiseChecks()) {
    return false;
  }
  NoisePrepareSeed(TEST_SEED);
  if (!NoisePreparedMatches(PREPARED_SAMPLES)) {
    LogError("NOISE_TEST: FAIL a prepared gradient or warped field samples "
             "differently from a fresh preparation");
    return false;
  }
  LogInfo("NOISE_TEST: ok prepared gradient and warped fields match fresh "
          "preparation");
  if (!CheckCdfTable()) {
    return false;
  }
  static Fixture SFixture;
  PrepareFixture(&SFixture, TEST_SEED);
  RunBench(&SFixture);
  return true;
}

bool RunNoiseCdfBuilder(const char *DescPath, const char *OutPath) {
  enum { SEEDS = 64, SAMPLES_PER_SEED = 65536 };
  const int64_t SPAN = 4000000;
  const double MEDIAN = 0.5;
  // "file.json#key" reads the field object stored under key, so a table can be
  // built straight from noise.json.
  char FilePath[FILEIO_MAX_PATH];
  (void)snprintf(FilePath, sizeof(FilePath), "%s", DescPath);
  char *Key = strrchr(FilePath, '#');
  if (Key != NULL) {
    *Key++ = '\0';
  }
  char *Text = ReadTextFile(FilePath);
  cJSON *Root = (Text != NULL) ? cJSON_Parse(Text) : NULL;
  free(Text);
  const cJSON *Field =
      (Key != NULL) ? cJSON_GetObjectItemCaseSensitive(Root, Key) : Root;
  if (cJSON_IsObject(Field) == 0) {
    LogError("NOISE_CDF: %s is missing or not a JSON object", DescPath);
    cJSON_Delete(Root);
    return false;
  }
  NoiseFieldDesc Desc = NoiseDefaultDesc();
  ReadNoiseFieldDesc(Field, &Desc, FilePath);
  cJSON_Delete(Root);

  NoiseCdfSampling Sampling = {.FirstSeed = 1,
                               .Seeds = SEEDS,
                               .SamplesPerSeed = SAMPLES_PER_SEED,
                               .Span = SPAN};
  NoiseCdfTable Table;
  double Start = OsGetTimeSeconds();
  if (!NoiseCdfBuild(&Table, &Desc, &Sampling) ||
      !NoiseCdfWriteJson(&Table, &Desc, OutPath)) {
    LogError("NOISE_CDF: could not build the table for %s", DescPath);
    return false;
  }
  LogInfo("NOISE_CDF: wrote %s from %d seeds x %d samples in %.2f s (median "
          "%.5f, q0.68 %.5f)",
          OutPath, SEEDS, SAMPLES_PER_SEED, OsGetTimeSeconds() - Start,
          NoiseCdfQuantile(&Table, MEDIAN), NoiseCdfQuantile(&Table, OCEAN_SHARE));
  return true;
}
