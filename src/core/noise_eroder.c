#include "core/noise_eroder.h"
#include "core/hash.h"
#include <math.h>

static const double TWO_PI = 6.283185307179586;

void NoiseSinCosTurns(double Turns, double *Sin, double *Cos) {
  // Inverse factorials for the Taylor series on [-pi/4, pi/4]; the first
  // omitted terms are below 5e-17.
  const double INV_FACT[] = {1.0,
                             1.0,
                             0.5,
                             0.16666666666666666,
                             0.041666666666666664,
                             0.0083333333333333332,
                             0.0013888888888888889,
                             0.00019841269841269841,
                             2.4801587301587302e-05,
                             2.7557319223985893e-06,
                             2.7557319223985888e-07,
                             2.5052108385441720e-08,
                             2.0876756987868100e-09,
                             1.6059043836821613e-10,
                             1.1470745597729725e-11,
                             7.6471637318198164e-13,
                             4.7794773323873853e-14};
  enum { SIN_LAST = 15, COS_LAST = 16, QUADRANTS = 4 };
  const double QUARTER = 0.25;
  const double ROUND_HALF = 0.5;

  double Fraction = Turns - (double)NoiseFloorToInt(Turns);
  int Quadrant = (int)((Fraction * (double)QUADRANTS) + ROUND_HALF);
  double Angle = (Fraction - ((double)Quadrant * QUARTER)) * TWO_PI;
  double Square = Angle * Angle;

  double SinPoly = INV_FACT[SIN_LAST];
  for (int Term = SIN_LAST - 2; Term >= 1; Term -= 2) {
    SinPoly = (SinPoly * -Square) + INV_FACT[Term];
  }
  double S = SinPoly * Angle;
  double CosPoly = INV_FACT[COS_LAST];
  for (int Term = COS_LAST - 2; Term >= 0; Term -= 2) {
    CosPoly = (CosPoly * -Square) + INV_FACT[Term];
  }
  double C = CosPoly;

  switch (Quadrant % QUADRANTS) {
  case 1:
    *Sin = C;
    *Cos = -S;
    break;
  case 2:
    *Sin = -S;
    *Cos = -C;
    break;
  case 3:
    *Sin = -C;
    *Cos = S;
    break;
  default:
    *Sin = S;
    *Cos = C;
    break;
  }
}

NoiseEroderParams NoiseEroderDefaults(void) {
  const int64_t MAX_PERIOD = 512;
  const int64_t MIN_PERIOD = 16;
  const double AMPLITUDE = 40.0;
  const double GAIN = 0.5;
  const double FLAT_K = 8.0;
  const double COS_DAMPING = 0.6;
  const double FEEDBACK = 1.0;
  const double JITTER = 0.35;
  NoiseEroderParams Params = {.MaxPeriod = MAX_PERIOD,
                              .MinPeriod = MIN_PERIOD,
                              .Amplitude = AMPLITUDE,
                              .Gain = GAIN,
                              .FlatK = FLAT_K,
                              .CosDamping = COS_DAMPING,
                              .Feedback = FEEDBACK,
                              .Jitter = JITTER};
  return Params;
}

void NoiseEroderPrepare(NoiseEroder *Out, const NoiseEroderParams *Params,
                        uint64_t Seed) {
  const double MAX_JITTER = 0.5;
  int64_t MinPeriod = (Params->MinPeriod > 1) ? Params->MinPeriod : 1;
  int64_t Period = Params->MaxPeriod;
  double Amplitude = Params->Amplitude;
  int Count = 0;
  Out->AmplitudeSum = 0.0;
  while (Period >= MinPeriod && Count < NOISE_ERODER_MAX_OCTAVES) {
    Out->Octaves[Count] = (NoiseEroderOctave){
        .Period = Period,
        .InvPeriod = 1.0 / (double)Period,
        .Seed = SplitMix64(Seed + (uint64_t)Count),
        .Amplitude = Amplitude};
    Out->AmplitudeSum += (Amplitude < 0.0) ? -Amplitude : Amplitude;
    Amplitude *= Params->Gain;
    Period /= 2;
    Count++;
  }
  Out->Count = Count;
  Out->FlatK = Params->FlatK;
  Out->CosDamping = Params->CosDamping;
  Out->Feedback = Params->Feedback;
  double Jitter = (Params->Jitter > 0.0) ? Params->Jitter : 0.0;
  Out->Jitter = (Jitter < MAX_JITTER) ? Jitter : MAX_JITTER;
}

typedef struct {
  double Sin;    // smoothstep-blended sine of the four corners
  double Cos;    // the same blend of their cosines
  double DSinU;  // derivative of Sin per cell, stripe direction held fixed
  double DSinV;
} StripeBlend;

// Smoothstep weight of the corner at Side (0 or 1) and its derivative.
static void CornerWeight(double Fraction, int Side, double *Weight,
                         double *Slope) {
  const double CUBIC = 3.0;
  const double CUBIC_SLOPE = 6.0;
  double Smooth = Fraction * Fraction * (CUBIC - (Fraction + Fraction));
  double SmoothSlope = CUBIC_SLOPE * Fraction * (1.0 - Fraction);
  *Weight = (Side != 0) ? Smooth : 1.0 - Smooth;
  *Slope = (Side != 0) ? SmoothSlope : -SmoothSlope;
}

static StripeBlend BlendStripes(const NoiseEroder *Eroder, uint64_t Seed,
                                int64_t CellU, int64_t CellV, double FracU,
                                double FracV, double DirU, double DirV) {
  const uint64_t MASK16 = 0xFFFFULL;
  // Maps 16 hash bits to [-1, 1).
  const double SIGNED_UNIT16 = 2.0 / 65536.0;
  const double UNIT32 = 1.0 / 4294967296.0;
  const unsigned int SHIFT_V = 16U;
  const unsigned int SHIFT_PHASE = 32U;

  StripeBlend Blend = {0.0, 0.0, 0.0, 0.0};
  for (int Corner = 0; Corner < 4; Corner++) {
    int SideU = Corner & 1;
    int SideV = Corner >> 1;
    uint64_t Hash = NoiseLatticeHash(CellU + SideU, CellV + SideV, Seed);
    double JitterU =
        (((double)(Hash & MASK16) * SIGNED_UNIT16) - 1.0) * Eroder->Jitter;
    double JitterV =
        (((double)((Hash >> SHIFT_V) & MASK16) * SIGNED_UNIT16) - 1.0) *
        Eroder->Jitter;
    double Phase = (double)(Hash >> SHIFT_PHASE) * UNIT32;

    double OffsetU = FracU - (double)SideU - JitterU;
    double OffsetV = FracV - (double)SideV - JitterV;
    double Sin = 0.0;
    double Cos = 0.0;
    NoiseSinCosTurns((OffsetU * DirU) + (OffsetV * DirV) + Phase, &Sin, &Cos);

    double WeightU = 0.0;
    double SlopeU = 0.0;
    double WeightV = 0.0;
    double SlopeV = 0.0;
    CornerWeight(FracU, SideU, &WeightU, &SlopeU);
    CornerWeight(FracV, SideV, &WeightV, &SlopeV);
    double Weight = WeightU * WeightV;
    double Wave = Weight * Cos * TWO_PI;

    Blend.Sin += Weight * Sin;
    Blend.Cos += Weight * Cos;
    Blend.DSinU += (SlopeU * WeightV * Sin) + (Wave * DirU);
    Blend.DSinV += (WeightU * SlopeV * Sin) + (Wave * DirV);
  }
  return Blend;
}

NoiseEroderResult NoiseEroderSample(const NoiseEroder *Eroder, int64_t X,
                                    int64_t Z, double OffsetX, double OffsetZ,
                                    double HostDx, double HostDz) {
  NoiseEroderResult Out = {0.0, 0.0, 0.0, 0.0};
  double GradX = HostDx;
  double GradZ = HostDz;
  double Damping = 1.0;

  for (int Index = 0; Index < Eroder->Count; Index++) {
    const NoiseEroderOctave *Octave = &Eroder->Octaves[Index];
    double SlopeSq = (GradX * GradX) + (GradZ * GradZ);
    double Steepness = Eroder->FlatK * SlopeSq;
    double Mask = (Steepness / (Steepness + 1.0)) * Damping;
    if (Mask <= 0.0) {
      // Flat ground: no stripe direction, and nothing to carve.
      break;
    }

    // Contour direction: the running gradient turned 90 degrees.
    double InvLength = 1.0 / sqrt(SlopeSq);
    double DirU = -GradZ * InvLength;
    double DirV = GradX * InvLength;

    int64_t CellU = 0;
    int64_t CellV = 0;
    double FracU = 0.0;
    double FracV = 0.0;
    NoiseSplitCell(X, OffsetX, Octave->Period, Octave->InvPeriod, &CellU,
                   &FracU);
    NoiseSplitCell(Z, OffsetZ, Octave->Period, Octave->InvPeriod, &CellV,
                   &FracV);
    StripeBlend Blend = BlendStripes(Eroder, Octave->Seed, CellU, CellV, FracU,
                                     FracV, DirU, DirV);

    double Height = Octave->Amplitude * Mask;
    double PerBlock = Height * Octave->InvPeriod;
    double DeltaDx = Blend.DSinU * PerBlock;
    double DeltaDz = Blend.DSinV * PerBlock;
    Out.Delta += Height * Blend.Sin;
    Out.Dx += DeltaDx;
    Out.Dz += DeltaDz;
    GradX += Eroder->Feedback * DeltaDx;
    GradZ += Eroder->Feedback * DeltaDz;

    double AbsCos = (Blend.Cos < 0.0) ? -Blend.Cos : Blend.Cos;
    Damping *= 1.0 - Eroder->CosDamping + (Eroder->CosDamping * AbsCos);
  }

  if (Eroder->AmplitudeSum > 0.0) {
    double Ridge = Out.Delta / Eroder->AmplitudeSum;
    if (Ridge > 1.0) {
      Ridge = 1.0;
    } else if (Ridge < -1.0) {
      Ridge = -1.0;
    }
    Out.Ridge = Ridge;
  }
  return Out;
}
