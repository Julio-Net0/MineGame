#ifndef WORLD_SURFACE_H
#define WORLD_SURFACE_H

#include "core/vecmath.h"
#include "world/terrain_shape.h"
#include <stdint.h>

// GetPreliminarySurface (declared in world/terrain_shape.h, re-exported here)
// is a pure 2D estimate of where a column's terrain surface lies. Biome Depth,
// structure and flora checks, spawn placement and the /biome command all read
// it, so none of them can drift from one another.
//
// It is the bilinear blend of the terrain shape's Base between the four
// surrounding lattice columns: pure, cheap, and cached. Where the 3D terrain
// field displaces the surface (overhangs, cliffs) it is only the 2D
// approximation those consumers need; the real surface is whatever the density
// produces.

typedef struct {
  int X;
  int Z;
  // Terrain top of the spawn column (GetTerrainTop), not the preliminary
  // surface: the player has to land on what was actually generated.
  int Surface;
  Vec3 FeetPosition;
} SpawnPoint;

// Deterministic per seed. A macro search walks square rings 256 blocks apart
// around (0, 0), out to 32k blocks, to the first position at least 300 blocks
// inland of the continent coast (SampleCoastDistance); a block-by-block spiral
// around it (radius SPAWN_SEARCH_RADIUS) then picks the first column whose
// terrain top is above its water level. Without such a position the spiral
// runs around the deepest-inland one seen; only a world with no dry land
// within reach spawns on the water at (0, 0), with an error logged.
SpawnPoint FindSpawnColumn(uint64_t Seed);

#endif
