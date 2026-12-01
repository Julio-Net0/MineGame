#ifndef CORE_NOISE_H
#define CORE_NOISE_H

#include "core/noise_grad.h"
#include <stdbool.h>
#include <stdint.h>

// Renderer-free noise facility owned by the engine.
//
// The vendored FastNoiseLite implementation is instantiated only inside
// noise.c, and no library type crosses this header. Callers describe a field
// with engine-owned types and sample it through a handle, which is what lets the
// backend be replaced (for example by a SIMD library) without touching world
// code.
//
// A field stores its parameters and a salt, never a seed. Every sample takes the
// world seed and derives, from SplitMix64(Seed ^ Salt), both the library seed
// and a fractional shift of the sampling domain, so the samplers built on top
// stay pure functions of their seed argument, fields can be defined before the
// world seed is known, and the world origin is not a lattice point (where
// gradient noise is zero for every seed).
//
// Fields are defined during startup, before the chunk workers exist, and are
// read-only afterwards: concurrent sampling takes no lock.

typedef enum {
  NOISE_KIND_OPENSIMPLEX2 = 0,
  NOISE_KIND_OPENSIMPLEX2S,
  NOISE_KIND_PERLIN,
  NOISE_KIND_VALUE,
  NOISE_KIND_CELLULAR,
  // The engine's own 2D simplex (core/noise_grad.h): exact at any distance and
  // with analytic gradients. Only fBm and ridged fractals; 3D sampling reads
  // the (X, Z) plane.
  NOISE_KIND_GRADIENT
} NoiseKind;

typedef enum {
  NOISE_FRACTAL_NONE = 0,
  NOISE_FRACTAL_FBM,
  NOISE_FRACTAL_RIDGED,
  NOISE_FRACTAL_PINGPONG
} NoiseFractal;

// Domain warp: the sampling position is displaced by up to Amplitude blocks
// before the field is read. Off while Amplitude is 0, which is the default.
// FastNoiseLite kinds warp with its OpenSimplex2 gradient warp; the gradient
// kind warps with two fBm layers of its own and adds the displacement to the
// in-cell fraction, never to the absolute coordinate.
typedef struct {
  float Amplitude;
  // Wavelength in blocks wins when positive; otherwise Frequency is used.
  int Wavelength;
  float Frequency;
  int Octaves;
  float Lacunarity;
  float Gain;
} NoiseWarpDesc;

typedef struct {
  NoiseKind Kind;
  NoiseFractal Fractal;
  int Octaves;
  float Frequency;
  // Blocks per cycle of the first octave. When positive it replaces Frequency
  // (as 1 / Wavelength for FastNoiseLite kinds); the gradient kind needs whole
  // blocks and rounds 1 / Frequency when this is 0.
  int Wavelength;
  float Lacunarity;
  float Gain;
  // Rotates 3D sampling so XZ planes show no lattice alignment; meant for
  // Y-up voxel terrain. Ignored by 2D sampling.
  bool ImproveXZ;
  NoiseWarpDesc Warp;
} NoiseFieldDesc;

typedef int NoiseField;

enum {
  NOISE_FIELD_INVALID = -1,
  NOISE_MAX_FIELDS = 64
};

// Defines *Field from Desc and Salt. A field still NOISE_FIELD_INVALID is
// created; an existing one is redefined in place, so repeated initialization
// never exhausts the table. Returns false when the table is full.
bool NoiseFieldDefine(NoiseField *Field, const NoiseFieldDesc *Desc,
                      uint64_t Salt);

// Prepares every defined field for one world seed: samples with that seed then
// use a ready state instead of seeding a copy per sample. Values are identical
// either way; other seeds keep working through the per-sample path. Call after
// all fields are defined and before any thread samples (redefining a field
// drops its preparation).
void NoisePrepareSeed(uint64_t Seed);

// Self-test: every prepared field samples exactly like a field prepared afresh
// for the same seed.
bool NoisePreparedMatches(int SamplesPerField);

// Fractal output is normalized by the library, roughly within [-1, 1] for any
// octave count. An invalid handle samples as 0.
float NoiseSample2D(NoiseField Field, uint64_t Seed, float X, float Z);
float NoiseSample3D(NoiseField Field, uint64_t Seed, float X, float Y, float Z);

// Full-precision 2D sample at block (X, Z) plus a sub-block offset: the value
// and its gradient per block. Gradients exist only for the gradient kind; other
// kinds return their value (read at float precision) with a zero gradient.
NoiseGrad NoiseSampleGrad2D(NoiseField Field, uint64_t Seed, int64_t X,
                            int64_t Z, double OffsetX, double OffsetZ);

// Parse the lower-case names used by data files ("opensimplex2", "fbm", ...).
// Return false and leave *Out untouched for an unknown name.
bool NoiseParseKind(const char *Name, NoiseKind *Out);
bool NoiseParseFractal(const char *Name, NoiseFractal *Out);
const char *NoiseKindName(NoiseKind Kind);
const char *NoiseFractalName(NoiseFractal Fractal);

// Defaults shared by every data-driven field: OpenSimplex2 fBm, no warp.
NoiseFieldDesc NoiseDefaultDesc(void);

// Stable 64-bit identity of everything that shapes a field's value
// distribution (kind, fractal, octaves, effective frequency or wavelength,
// lacunarity, gain, rotation, warp). The salt is excluded: it only picks which
// seed-dependent instance is drawn.
uint64_t NoiseFieldDescHash(const NoiseFieldDesc *Desc);

// The parameters NoiseFieldDefine gives a gradient-kind field for Desc.
NoiseGradParams NoiseGradParamsFromDesc(const NoiseFieldDesc *Desc);

// Samples Desc at Count block positions as a field defined with Salt would be
// sampled with Seed, without taking a slot in the field table. Meant for
// offline tools such as the CDF builder; returns false when out of memory.
bool NoiseSampleDescBatch(const NoiseFieldDesc *Desc, uint64_t Salt,
                          uint64_t Seed, int Count, const int64_t *X,
                          const int64_t *Z, double *Out);

#endif
