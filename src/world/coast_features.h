#ifndef WORLD_COAST_FEATURES_H
#define WORLD_COAST_FEATURES_H

#include <stdbool.h>
#include <stdint.h>

// Detail added to the continent coast distance S (terrain_shape.h,
// SampleCoastDistance), everything in blocks of S, so the shape, biomes,
// spawn, far LOD and the atlas see it through the one coast distance:
//
// - Coastline detail: noise of 4k down to 256 blocks moves the coast
//   in a band around S = 0, giving bays and peninsulas.
// - Fjords: thin ridged-noise lines cut inlets inland where a slow mask
//   allows them.
// - Islands raise S above 0 off the continents; S becomes the higher of the
//   continent's and the islands' values, so an island gets a beach, an
//   underwater flank and land biomes like any coast:
//   deep-ocean island noise, hotspot chains on a jittered grid with a
//   maxH * (1 - d)^2 profile, and an archipelago band off the coast.
//
// Noise fields live in assets/worldgen/noise.json, parameters in
// assets/worldgen/coast.json. Written during startup, read-only afterwards.

void InitCoastFeatures(void);

// The coast feature fields from noise.json; missing entries keep defaults.
void LoadCoastNoise(const char *FilePath);

// Parameters from coast.json; a missing or rejected file disables every
// feature, with the reason logged.
void LoadCoastFeatures(const char *FilePath);

// True once a coast.json was accepted; false leaves plain coasts.
bool CoastFeaturesLoaded(void);

// S at block column (X, Z) with every feature applied, from the continent's
// own coast distance there. *OutHotspotCoast receives the hotspot chains' S
// on its own (very negative where no chain reaches), for their volcanic cones.
float ApplyCoastFeatures(int X, int Z, uint64_t Seed, float ContinentCoast,
                         float *OutHotspotCoast);

#endif
