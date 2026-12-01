#ifndef CORE_NOISE_ERODER_H
#define CORE_NOISE_ERODER_H

#include "core/noise_grad.h"
#include <stdbool.h>
#include <stdint.h>

// Slope-aligned gully erosion applied on top of a host height field.
//
// Each octave lays sine stripes that oscillate along the contour direction (the
// running gradient turned 90 degrees), so their crests and troughs run downhill
// as ridges and gullies. Four lattice corners per octave, each jittered and
// given a random phase, are blended with smoothstep weights. Each octave's
// derivative joins the running gradient, so finer gullies follow the slopes the
// coarser ones carved. Flat ground is left alone by the mask
// 1 - 1 / (FlatK * |gradient|^2 + 1), and after every octave the mask is damped
// by the octave's blended |cos|, which keeps finer octaves off crest lines and
// gully floors.
//
// Like noise_grad, it is exact at any distance (int64 cell plus fraction) and
// uses only basic IEEE double operations, including its own sine.

enum { NOISE_ERODER_MAX_OCTAVES = 12 };

typedef struct {
  int64_t MaxPeriod;  // blocks, coarsest stripe wavelength (and cell size)
  int64_t MinPeriod;  // blocks, finest; periods halve from MaxPeriod
  double Amplitude;   // height of the coarsest octave, blocks
  double Gain;        // amplitude ratio per octave; 0.5 keeps slopes even
  double FlatK;       // flat-ground mask steepness
  double CosDamping;  // 0 = no damping, 1 = multiply the mask by |cos|
  double Feedback;    // share of each octave's derivative fed forward
  double Jitter;      // corner jitter, in cells, at most 0.5
} NoiseEroderParams;

typedef struct {
  int64_t Period;
  double InvPeriod;
  uint64_t Seed;
  double Amplitude;
} NoiseEroderOctave;

typedef struct {
  NoiseEroderOctave Octaves[NOISE_ERODER_MAX_OCTAVES];
  int Count;
  double AmplitudeSum;
  double FlatK;
  double CosDamping;
  double Feedback;
  double Jitter;
} NoiseEroder;

typedef struct {
  double Delta; // height added to the host, blocks
  double Dx;    // gradient of Delta, per block (direction frozen per octave)
  double Dz;
  double Ridge; // Delta / AmplitudeSum in [-1, 1]: > 0 ridge, < 0 gully
} NoiseEroderResult;

NoiseEroderParams NoiseEroderDefaults(void);
void NoiseEroderPrepare(NoiseEroder *Out, const NoiseEroderParams *Params,
                        uint64_t Seed);

// HostDx and HostDz are the host height's gradient at the position. The output
// gradient treats each octave's stripe direction and mask as constant, the
// usual approximation of this technique (exact for one octave over a planar
// host).
NoiseEroderResult NoiseEroderSample(const NoiseEroder *Eroder, int64_t X,
                                    int64_t Z, double OffsetX, double OffsetZ,
                                    double HostDx, double HostDz);

// sin and cos of 2 * pi * Turns from fixed polynomials, identical on every
// platform. Error under 1e-15.
void NoiseSinCosTurns(double Turns, double *Sin, double *Cos);

#endif
