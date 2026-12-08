#ifndef WORLD_CLIMATE_H
#define WORLD_CLIMATE_H

#include <stdbool.h>
#include <stdint.h>

// Climate v2: temperature, humidity and a sub-biome variant, each in [0, 1].
//
// Every axis is a macro gradient-noise field (int64 lattice plus a double
// fraction, no libm transcendental) mapped through its CDF table to a uniform
// value, read at a position displaced by a shared edge warp so the borders the
// thresholds draw wander instead of following the smooth field. Temperature
// drops with height above LapseStart; offshore it blends into a slower sea
// surface temperature field, so the ocean bands are broad and smooth;
// humidity falls inland with the coast distance (continentality) and, when the
// rain shadow is on, behind high ground upwind. A small per-column hash
// dither, optional, breaks the last smooth contour at block scale.
//
// The one definition shared by biome selection and the terrain shape
// modifiers. Configured during startup only; read-only and lock-free after.

typedef struct {
  float Temperature;
  float Humidity;
  float Variant;
} ClimateSample;

// Built-in defaults, so climate sampling is defined before any file loads.
void ClimateInit(void);

// The "climate" settings of a parsed biome params file (a cJSON object); any
// key absent keeps its value. FilePath is for messages only.
struct cJSON;
void ClimateLoad(const struct cJSON *Root, const char *FilePath);

// Climate of the column at (X, Z): Height is the terrain height the lapse
// reads (the terrain before landform modifiers and rivers), Coast the signed
// coast distance (positive inland). Dither adds the per-column hash dither.
ClimateSample ClimateAt(int X, int Z, float Height, float Coast, bool Dither,
                        uint64_t Seed);

// ClimateAt without the rain shadow, which costs upwind terrain samples. The
// shadow only lowers humidity, by at most ClimateRainShadowMax() of it, so
// the shadowed humidity lies in [Humidity * (1 - max), Humidity]; for scans
// that need a cheap bound, such as the biome search.
ClimateSample ClimateAtUnshadowed(int X, int Z, float Height, float Coast,
                                  bool Dither, uint64_t Seed);

// The rain shadow factor at (X, Z) in [0, 1] (0 with the shadow off): the
// share of humidity the high ground upwind takes away.
float ClimateRainShadow(int X, int Z, uint64_t Seed);

// How much the lapse rate lowers temperature at Height (blocks) relative to
// the lowland: Lapse * max(0, Height - LapseStart).
float ClimateLapseDrop(float Height);

// Whether the rain shadow is enabled (biome_params.json climate.rainShadow).
bool ClimateRainShadowOn(void);

// The largest share of humidity the rain shadow can take away (0 when off).
float ClimateRainShadowMax(void);

#endif
