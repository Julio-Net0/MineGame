#ifndef CORE_NOISE_CDF_H
#define CORE_NOISE_CDF_H

#include "core/noise.h"
#include <stdbool.h>
#include <stdint.h>

// Quantile table of a noise field's value distribution, measured over many
// seeds. Mapping a value through it gives u in [0, 1] with a uniform
// distribution, so a threshold on u sets an exact area share (for example the
// ocean share) whatever the field's octaves, warp or gain.
//
// The table records the identity of the field it was measured from
// (NoiseFieldDescHash). Loading it for a field with any other description
// fails, so a later tweak of the field cannot silently shift the shares.

enum { NOISE_CDF_BINS = 256 };

typedef struct {
  // Quantiles[i] is the value below which a share i / NOISE_CDF_BINS of all
  // samples lies; Quantiles[0] and Quantiles[NOISE_CDF_BINS] are the observed
  // minimum and maximum.
  double Quantiles[NOISE_CDF_BINS + 1];
  uint64_t SourceHash;
  int Seeds;
  int SamplesPerSeed;
} NoiseCdfTable;

typedef struct {
  uint64_t FirstSeed;   // seeds FirstSeed .. FirstSeed + Seeds - 1
  int Seeds;
  int SamplesPerSeed;
  int64_t Span;         // samples lie in [-Span, Span] on both axes
} NoiseCdfSampling;

// Samples Desc (as a gradient or FastNoiseLite field) at uniformly scattered
// block positions for every seed and stores the quantiles. Returns false when
// out of memory or the sampling is empty.
bool NoiseCdfBuild(NoiseCdfTable *Out, const NoiseFieldDesc *Desc,
                   const NoiseCdfSampling *Sampling);

// u in [0, 1] for a field value: piecewise linear between quantiles, clamped
// outside the observed range.
double NoiseCdfToUniform(const NoiseCdfTable *Table, double Value);

// The field value below which a Share in [0, 1] of the samples lies.
double NoiseCdfQuantile(const NoiseCdfTable *Table, double Share);

// The JSON file holds the quantiles, the sampling, the source hash (as a hex
// string) and a readable copy of the field description.
bool NoiseCdfWriteJson(const NoiseCdfTable *Table, const NoiseFieldDesc *Desc,
                       const char *Path);

// Loads a table and checks it was measured from Expected; logs an error and
// returns false on a missing file, a malformed table or a source mismatch.
bool NoiseCdfReadJson(NoiseCdfTable *Out, const NoiseFieldDesc *Expected,
                      const char *Path);

// Scattered sample position Index of one seed, as the builder draws them.
void NoiseCdfSamplePosition(const NoiseCdfSampling *Sampling, uint64_t Seed,
                            int Index, int64_t *X, int64_t *Z);

#endif
