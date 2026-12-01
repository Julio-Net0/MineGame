#include "core/noise.h"
#include "core/hash.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

// This file is the only place the vendored noise header may be included, so
// its fnl* implementation is compiled exactly once.
#define FNL_IMPL
#include "third_party/FastNoiseLite.h"

typedef struct {
  float X;
  float Y;
  float Z;
} DomainOffset;

// What one seed of a FastNoiseLite field samples with: the seeded field state,
// the seeded warp state, and the domain shift.
typedef struct {
  fnl_state Main;
  fnl_state Warp;
  DomainOffset Offset;
} FnlSeeded;

typedef struct {
  NoiseKind Kind;
  fnl_state Template;
  fnl_state WarpTemplate;
  bool HasWarp;
  NoiseGradParams GradParams;
  uint64_t Salt;
  // The field already seeded and shifted for one world seed, so samples with
  // that seed skip the per-sample copy and hashing. Written only by
  // NoisePrepareSeed, before any worker thread exists.
  bool HasPrepared;
  uint64_t PreparedSeed;
  FnlSeeded Prepared;
  NoiseGradNoise PreparedGrad;
} NoiseSlot;

typedef struct {
  NoiseSlot Slots[NOISE_MAX_FIELDS];
  int Count;
} NoiseTable;

static NoiseTable *GetNoiseTable(void) {
  static NoiseTable STable = {.Count = 0};
  return &STable;
}

static fnl_noise_type ToFnlKind(NoiseKind Kind) {
  switch (Kind) {
  case NOISE_KIND_OPENSIMPLEX2S:
    return FNL_NOISE_OPENSIMPLEX2S;
  case NOISE_KIND_PERLIN:
    return FNL_NOISE_PERLIN;
  case NOISE_KIND_VALUE:
    return FNL_NOISE_VALUE;
  case NOISE_KIND_CELLULAR:
    return FNL_NOISE_CELLULAR;
  case NOISE_KIND_OPENSIMPLEX2:
  case NOISE_KIND_GRADIENT:
  default:
    return FNL_NOISE_OPENSIMPLEX2;
  }
}

static fnl_fractal_type ToFnlFractal(NoiseFractal Fractal) {
  switch (Fractal) {
  case NOISE_FRACTAL_FBM:
    return FNL_FRACTAL_FBM;
  case NOISE_FRACTAL_RIDGED:
    return FNL_FRACTAL_RIDGED;
  case NOISE_FRACTAL_PINGPONG:
    return FNL_FRACTAL_PINGPONG;
  case NOISE_FRACTAL_NONE:
  default:
    return FNL_FRACTAL_NONE;
  }
}

NoiseFieldDesc NoiseDefaultDesc(void) {
  const int DEFAULT_OCTAVES = 3;
  const float DEFAULT_FREQUENCY = 0.01F;
  const float DEFAULT_LACUNARITY = 2.0F;
  const float DEFAULT_GAIN = 0.5F;

  NoiseFieldDesc Desc = {.Kind = NOISE_KIND_OPENSIMPLEX2,
                         .Fractal = NOISE_FRACTAL_FBM,
                         .Octaves = DEFAULT_OCTAVES,
                         .Frequency = DEFAULT_FREQUENCY,
                         .Wavelength = 0,
                         .Lacunarity = DEFAULT_LACUNARITY,
                         .Gain = DEFAULT_GAIN,
                         .ImproveXZ = false,
                         .Warp = {.Amplitude = 0.0F,
                                  .Wavelength = 0,
                                  .Frequency = DEFAULT_FREQUENCY,
                                  .Octaves = 1,
                                  .Lacunarity = DEFAULT_LACUNARITY,
                                  .Gain = DEFAULT_GAIN}};
  return Desc;
}

static float EffectiveFrequency(int Wavelength, float Frequency) {
  return (Wavelength > 0) ? 1.0F / (float)Wavelength : Frequency;
}

static int64_t EffectiveWavelength(int Wavelength, float Frequency) {
  if (Wavelength > 0) {
    return Wavelength;
  }
  if (Frequency <= 0.0F) {
    return 1;
  }
  const double ROUND_HALF = 0.5;
  int64_t Rounded = (int64_t)((1.0 / (double)Frequency) + ROUND_HALF);
  return (Rounded > 0) ? Rounded : 1;
}

static bool WarpEnabled(const NoiseWarpDesc *Warp) {
  return Warp->Amplitude != 0.0F && Warp->Octaves > 0;
}

NoiseGradParams NoiseGradParamsFromDesc(const NoiseFieldDesc *Desc) {
  NoiseGradParams Params;
  Params.Main.Wavelength = EffectiveWavelength(Desc->Wavelength, Desc->Frequency);
  Params.Main.Octaves =
      (Desc->Fractal == NOISE_FRACTAL_NONE || Desc->Octaves < 1) ? 1
                                                                 : Desc->Octaves;
  Params.Main.Lacunarity = (double)Desc->Lacunarity;
  Params.Main.Gain = (double)Desc->Gain;
  Params.Main.Ridged = Desc->Fractal == NOISE_FRACTAL_RIDGED;

  const NoiseWarpDesc *Warp = &Desc->Warp;
  Params.Warp.Wavelength = EffectiveWavelength(Warp->Wavelength, Warp->Frequency);
  Params.Warp.Octaves = WarpEnabled(Warp) ? Warp->Octaves : 0;
  Params.Warp.Lacunarity = (double)Warp->Lacunarity;
  Params.Warp.Gain = (double)Warp->Gain;
  Params.Warp.Ridged = false;
  Params.WarpAmplitude = WarpEnabled(Warp) ? (double)Warp->Amplitude : 0.0;
  return Params;
}

static fnl_state BuildWarpTemplate(const NoiseFieldDesc *Desc) {
  const NoiseWarpDesc *Warp = &Desc->Warp;
  fnl_state State = fnlCreateState();
  State.domain_warp_type = FNL_DOMAIN_WARP_OPENSIMPLEX2;
  State.domain_warp_amp = Warp->Amplitude;
  State.frequency = EffectiveFrequency(Warp->Wavelength, Warp->Frequency);
  State.octaves = (Warp->Octaves > 0) ? Warp->Octaves : 1;
  State.fractal_type = (Warp->Octaves > 1) ? FNL_FRACTAL_DOMAIN_WARP_PROGRESSIVE
                                           : FNL_FRACTAL_NONE;
  State.lacunarity = Warp->Lacunarity;
  State.gain = Warp->Gain;
  State.rotation_type_3d =
      Desc->ImproveXZ ? FNL_ROTATION_IMPROVE_XZ_PLANES : FNL_ROTATION_NONE;
  return State;
}

static void FillSlot(NoiseSlot *Slot, const NoiseFieldDesc *Desc,
                     uint64_t Salt) {
  fnl_state State = fnlCreateState();
  State.noise_type = ToFnlKind(Desc->Kind);
  State.fractal_type = ToFnlFractal(Desc->Fractal);
  State.octaves = (Desc->Octaves > 0) ? Desc->Octaves : 1;
  State.frequency = EffectiveFrequency(Desc->Wavelength, Desc->Frequency);
  State.lacunarity = Desc->Lacunarity;
  State.gain = Desc->Gain;
  State.rotation_type_3d =
      Desc->ImproveXZ ? FNL_ROTATION_IMPROVE_XZ_PLANES : FNL_ROTATION_NONE;

  Slot->Kind = Desc->Kind;
  Slot->Template = State;
  Slot->WarpTemplate = BuildWarpTemplate(Desc);
  Slot->HasWarp = WarpEnabled(&Desc->Warp);
  Slot->GradParams = NoiseGradParamsFromDesc(Desc);
  Slot->Salt = Salt;
  Slot->HasPrepared = false;
}

bool NoiseFieldDefine(NoiseField *Field, const NoiseFieldDesc *Desc,
                      uint64_t Salt) {
  NoiseTable *Table = GetNoiseTable();

  int Index = *Field;
  if (Index < 0 || Index >= Table->Count) {
    if (Table->Count >= NOISE_MAX_FIELDS) {
      return false;
    }
    Index = Table->Count;
    Table->Count++;
  }
  FillSlot(&Table->Slots[Index], Desc, Salt);
  *Field = Index;
  return true;
}

// Gradient noise is exactly zero on its lattice, so sampled unshifted every
// seed would put the same value at the world origin (and spawn at the same
// height). A per-field, per-seed shift of the sampling domain moves the origin
// off the lattice. Each component is a 24-bit value scaled to [-32768, 32768) in
// steps of 1/256: exactly representable in a float, small enough to cost no
// precision near the origin, and fractional so it never lands back on the
// lattice at a round frequency.
static float OffsetFromBits(uint64_t Bits) {
  const uint64_t MASK24 = 0xFFFFFFULL;
  const float STEPS_PER_BLOCK = 256.0F;
  const float HALF_RANGE = 32768.0F;
  return ((float)(Bits & MASK24) / STEPS_PER_BLOCK) - HALF_RANGE;
}

static DomainOffset OffsetFromHash(uint64_t Hash) {
  const unsigned int SHIFT_Y = 24U;
  const unsigned int SHIFT_Z = 48U;
  uint64_t Mixed = SplitMix64(Hash);
  // 64 bits hold only two full 24-bit fields; Z mixes once more.
  uint64_t MixedZ = SplitMix64(Mixed);
  DomainOffset Offset = {OffsetFromBits(Mixed), OffsetFromBits(Mixed >> SHIFT_Y),
                         OffsetFromBits(MixedZ >> SHIFT_Z)};
  return Offset;
}

static const NoiseSlot *FindSlot(NoiseField Field) {
  const NoiseTable *Table = GetNoiseTable();
  if (Field < 0 || Field >= Table->Count) {
    return NULL;
  }
  return &Table->Slots[Field];
}

static uint64_t FieldHash(const NoiseSlot *Slot, uint64_t Seed) {
  return SplitMix64(Seed ^ Slot->Salt);
}

// The templates are copied so concurrent samplers never write shared state;
// only the copies carry the per-sample seed.
static void SeedFnl(const NoiseSlot *Slot, uint64_t Seed, FnlSeeded *Out) {
  const unsigned int WARP_SEED_SHIFT = 32U;
  uint64_t Hash = FieldHash(Slot, Seed);
  Out->Main = Slot->Template;
  Out->Main.seed = (int)(uint32_t)Hash;
  Out->Warp = Slot->WarpTemplate;
  Out->Warp.seed = (int)(uint32_t)(SplitMix64(Hash) >> WARP_SEED_SHIFT);
  Out->Offset = OffsetFromHash(Hash);
}

static void SeedGrad(const NoiseSlot *Slot, uint64_t Seed, NoiseGradNoise *Out) {
  NoiseGradPrepare(Out, &Slot->GradParams, FieldHash(Slot, Seed));
}

void NoisePrepareSeed(uint64_t Seed) {
  NoiseTable *Table = GetNoiseTable();
  for (int Index = 0; Index < Table->Count; Index++) {
    NoiseSlot *Slot = &Table->Slots[Index];
    if (Slot->Kind == NOISE_KIND_GRADIENT) {
      SeedGrad(Slot, Seed, &Slot->PreparedGrad);
    } else {
      SeedFnl(Slot, Seed, &Slot->Prepared);
    }
    Slot->HasPrepared = true;
    Slot->PreparedSeed = Seed;
  }
}

// The prepared slot for Seed, or NULL when samples must prepare their own.
// FastNoiseLite never writes the state it samples, so threads share it.
static NoiseSlot *PreparedSlot(NoiseField Field, uint64_t Seed) {
  NoiseTable *Table = GetNoiseTable();
  if (Field < 0 || Field >= Table->Count) {
    return NULL;
  }
  NoiseSlot *Slot = &Table->Slots[Field];
  return (Slot->HasPrepared && Slot->PreparedSeed == Seed) ? Slot : NULL;
}

static float SampleFnl2D(bool HasWarp, FnlSeeded *Seeded, float X, float Z) {
  FNLfloat SampleX = X + Seeded->Offset.X;
  FNLfloat SampleZ = Z + Seeded->Offset.Z;
  if (HasWarp) {
    fnlDomainWarp2D(&Seeded->Warp, &SampleX, &SampleZ);
  }
  return fnlGetNoise2D(&Seeded->Main, SampleX, SampleZ);
}

static float SampleFnl3D(bool HasWarp, FnlSeeded *Seeded, float X, float Y,
                         float Z) {
  FNLfloat SampleX = X + Seeded->Offset.X;
  FNLfloat SampleY = Y + Seeded->Offset.Y;
  FNLfloat SampleZ = Z + Seeded->Offset.Z;
  if (HasWarp) {
    fnlDomainWarp3D(&Seeded->Warp, &SampleX, &SampleY, &SampleZ);
  }
  return fnlGetNoise3D(&Seeded->Main, SampleX, SampleY, SampleZ);
}

// Splits a float coordinate into its whole block and the remainder, exactly.
static NoiseGrad SampleGradFloat(const NoiseGradNoise *Noise, float X,
                                 float Z) {
  double FloorX = floor((double)X);
  double FloorZ = floor((double)Z);
  return NoiseGradSample(Noise, (int64_t)FloorX, (int64_t)FloorZ,
                         (double)X - FloorX, (double)Z - FloorZ);
}

bool NoisePreparedMatches(int SamplesPerField) {
  NoiseTable *Table = GetNoiseTable();
  // Coprime wraps spread the samples over a 3D region rather than a line.
  const float STEP = 7.37F;
  const int WRAP_Y = 61;
  const int WRAP_Z = 97;
  static NoiseGradNoise SFreshGrad;
  for (int Index = 0; Index < Table->Count; Index++) {
    NoiseSlot *Slot = &Table->Slots[Index];
    if (!Slot->HasPrepared) {
      continue;
    }
    bool IsGradient = Slot->Kind == NOISE_KIND_GRADIENT;
    FnlSeeded Fresh;
    if (IsGradient) {
      SeedGrad(Slot, Slot->PreparedSeed, &SFreshGrad);
    } else {
      SeedFnl(Slot, Slot->PreparedSeed, &Fresh);
    }
    for (int Sample = 0; Sample < SamplesPerField; Sample++) {
      float X = (float)Sample * STEP;
      float Y = (float)(Sample % WRAP_Y) * STEP;
      float Z = (float)(Sample % WRAP_Z) * -STEP;
      if (IsGradient) {
        NoiseGrad Prepared = SampleGradFloat(&Slot->PreparedGrad, X, Z);
        NoiseGrad Reference = SampleGradFloat(&SFreshGrad, X, Z);
        if (Prepared.Value != Reference.Value || Prepared.Dx != Reference.Dx ||
            Prepared.Dz != Reference.Dz) {
          return false;
        }
      } else if (SampleFnl3D(Slot->HasWarp, &Slot->Prepared, X, Y, Z) !=
                 SampleFnl3D(Slot->HasWarp, &Fresh, X, Y, Z)) {
        return false;
      }
    }
  }
  return true;
}

float NoiseSample2D(NoiseField Field, uint64_t Seed, float X, float Z) {
  NoiseSlot *Slot = PreparedSlot(Field, Seed);
  if (Slot != NULL) {
    if (Slot->Kind == NOISE_KIND_GRADIENT) {
      return (float)SampleGradFloat(&Slot->PreparedGrad, X, Z).Value;
    }
    return SampleFnl2D(Slot->HasWarp, &Slot->Prepared, X, Z);
  }
  const NoiseSlot *Unprepared = FindSlot(Field);
  if (Unprepared == NULL) {
    return 0.0F;
  }
  if (Unprepared->Kind == NOISE_KIND_GRADIENT) {
    NoiseGradNoise Noise;
    SeedGrad(Unprepared, Seed, &Noise);
    return (float)SampleGradFloat(&Noise, X, Z).Value;
  }
  FnlSeeded Seeded;
  SeedFnl(Unprepared, Seed, &Seeded);
  return SampleFnl2D(Unprepared->HasWarp, &Seeded, X, Z);
}

float NoiseSample3D(NoiseField Field, uint64_t Seed, float X, float Y,
                    float Z) {
  const NoiseSlot *Kind = FindSlot(Field);
  if (Kind != NULL && Kind->Kind == NOISE_KIND_GRADIENT) {
    return NoiseSample2D(Field, Seed, X, Z);
  }
  NoiseSlot *Slot = PreparedSlot(Field, Seed);
  if (Slot != NULL) {
    return SampleFnl3D(Slot->HasWarp, &Slot->Prepared, X, Y, Z);
  }
  if (Kind == NULL) {
    return 0.0F;
  }
  FnlSeeded Seeded;
  SeedFnl(Kind, Seed, &Seeded);
  return SampleFnl3D(Kind->HasWarp, &Seeded, X, Y, Z);
}

NoiseGrad NoiseSampleGrad2D(NoiseField Field, uint64_t Seed, int64_t X,
                            int64_t Z, double OffsetX, double OffsetZ) {
  const NoiseSlot *Slot = FindSlot(Field);
  NoiseGrad Out = {0.0, 0.0, 0.0};
  if (Slot == NULL) {
    return Out;
  }
  if (Slot->Kind != NOISE_KIND_GRADIENT) {
    Out.Value = (double)NoiseSample2D(Field, Seed, (float)((double)X + OffsetX),
                                      (float)((double)Z + OffsetZ));
    return Out;
  }
  if (Slot->HasPrepared && Slot->PreparedSeed == Seed) {
    return NoiseGradSample(&Slot->PreparedGrad, X, Z, OffsetX, OffsetZ);
  }
  NoiseGradNoise Noise;
  SeedGrad(Slot, Seed, &Noise);
  return NoiseGradSample(&Noise, X, Z, OffsetX, OffsetZ);
}

bool NoiseSampleDescBatch(const NoiseFieldDesc *Desc, uint64_t Salt,
                          uint64_t Seed, int Count, const int64_t *X,
                          const int64_t *Z, double *Out) {
  NoiseSlot *Slot = (NoiseSlot *)malloc(sizeof(NoiseSlot));
  if (Slot == NULL) {
    return false;
  }
  FillSlot(Slot, Desc, Salt);
  bool IsGradient = Slot->Kind == NOISE_KIND_GRADIENT;
  if (IsGradient) {
    SeedGrad(Slot, Seed, &Slot->PreparedGrad);
  } else {
    SeedFnl(Slot, Seed, &Slot->Prepared);
  }
  for (int Index = 0; Index < Count; Index++) {
    Out[Index] =
        IsGradient
            ? NoiseGradSample(&Slot->PreparedGrad, X[Index], Z[Index], 0.0, 0.0)
                  .Value
            : (double)SampleFnl2D(Slot->HasWarp, &Slot->Prepared,
                                  (float)X[Index], (float)Z[Index]);
  }
  free(Slot);
  return true;
}

static uint64_t MixValue(uint64_t Hash, uint64_t Value) {
  return SplitMix64(Hash ^ Value);
}

static uint64_t FloatBits(float Value) {
  uint32_t Bits = 0;
  memcpy(&Bits, &Value, sizeof(Bits));
  return Bits;
}

uint64_t NoiseFieldDescHash(const NoiseFieldDesc *Desc) {
  // Bumped whenever the hashed layout changes, so old tables never match.
  const uint64_t HASH_VERSION = 0x4E4F495345763101ULL;
  bool IsGradient = Desc->Kind == NOISE_KIND_GRADIENT;
  uint64_t Hash = SplitMix64(HASH_VERSION);
  Hash = MixValue(Hash, (uint64_t)Desc->Kind);
  Hash = MixValue(Hash, (uint64_t)Desc->Fractal);
  Hash = MixValue(Hash, (uint64_t)(int64_t)Desc->Octaves);
  Hash = MixValue(Hash, IsGradient ? (uint64_t)EffectiveWavelength(
                                         Desc->Wavelength, Desc->Frequency)
                                   : FloatBits(EffectiveFrequency(
                                         Desc->Wavelength, Desc->Frequency)));
  Hash = MixValue(Hash, FloatBits(Desc->Lacunarity));
  Hash = MixValue(Hash, FloatBits(Desc->Gain));
  Hash = MixValue(Hash, (uint64_t)(Desc->ImproveXZ ? 1 : 0));

  const NoiseWarpDesc *Warp = &Desc->Warp;
  if (!WarpEnabled(Warp)) {
    return MixValue(Hash, 0);
  }
  Hash = MixValue(Hash, FloatBits(Warp->Amplitude));
  Hash = MixValue(Hash, IsGradient ? (uint64_t)EffectiveWavelength(
                                         Warp->Wavelength, Warp->Frequency)
                                   : FloatBits(EffectiveFrequency(
                                         Warp->Wavelength, Warp->Frequency)));
  Hash = MixValue(Hash, (uint64_t)(int64_t)Warp->Octaves);
  Hash = MixValue(Hash, FloatBits(Warp->Lacunarity));
  return MixValue(Hash, FloatBits(Warp->Gain));
}

static const struct {
  const char *Name;
  NoiseKind Kind;
} KIND_NAMES[] = {{"opensimplex2", NOISE_KIND_OPENSIMPLEX2},
                  {"opensimplex2s", NOISE_KIND_OPENSIMPLEX2S},
                  {"perlin", NOISE_KIND_PERLIN},
                  {"value", NOISE_KIND_VALUE},
                  {"cellular", NOISE_KIND_CELLULAR},
                  {"gradient", NOISE_KIND_GRADIENT}};

static const struct {
  const char *Name;
  NoiseFractal Fractal;
} FRACTAL_NAMES[] = {{"none", NOISE_FRACTAL_NONE},
                     {"fbm", NOISE_FRACTAL_FBM},
                     {"ridged", NOISE_FRACTAL_RIDGED},
                     {"pingpong", NOISE_FRACTAL_PINGPONG}};

bool NoiseParseKind(const char *Name, NoiseKind *Out) {
  for (size_t Idx = 0; Idx < sizeof(KIND_NAMES) / sizeof(KIND_NAMES[0]); Idx++) {
    if (strcmp(Name, KIND_NAMES[Idx].Name) == 0) {
      *Out = KIND_NAMES[Idx].Kind;
      return true;
    }
  }
  return false;
}

bool NoiseParseFractal(const char *Name, NoiseFractal *Out) {
  for (size_t Idx = 0; Idx < sizeof(FRACTAL_NAMES) / sizeof(FRACTAL_NAMES[0]);
       Idx++) {
    if (strcmp(Name, FRACTAL_NAMES[Idx].Name) == 0) {
      *Out = FRACTAL_NAMES[Idx].Fractal;
      return true;
    }
  }
  return false;
}

const char *NoiseKindName(NoiseKind Kind) {
  for (size_t Idx = 0; Idx < sizeof(KIND_NAMES) / sizeof(KIND_NAMES[0]); Idx++) {
    if (KIND_NAMES[Idx].Kind == Kind) {
      return KIND_NAMES[Idx].Name;
    }
  }
  return "unknown";
}

const char *NoiseFractalName(NoiseFractal Fractal) {
  for (size_t Idx = 0; Idx < sizeof(FRACTAL_NAMES) / sizeof(FRACTAL_NAMES[0]);
       Idx++) {
    if (FRACTAL_NAMES[Idx].Fractal == Fractal) {
      return FRACTAL_NAMES[Idx].Name;
    }
  }
  return "unknown";
}
