#ifndef AUTOMATION_WORLDGEN_SURFACE_H
#define AUTOMATION_WORLDGEN_SURFACE_H

#include <stdbool.h>

enum {
  WORLDGEN_SURFACE_MIN_TILES = 1,
  WORLDGEN_SURFACE_MAX_TILES = 64,
  WORLDGEN_SURFACE_ERROR_CHARS = 256
};

// Surface and vegetation statistics from the real generator: Tiles x Tiles
// tiles of 128 x 128 blocks spread evenly over a 65536-block window centred on
// (CenterX, CenterZ). Every chunk column of a tile with land is generated in
// scratch chunks that never reach the world (terrain, structure pass, flora,
// the workers' order), and each land block column (ground above its water
// level, 8-block tile border dropped) is tallied:
//   <Name>_surface.json
//     biomes      per surface biome: land columns, canopy cover (a leaf block
//                 of any prefab above the ground), structures, flora on the
//                 ground, slope > 1 columns and their cover, patch-block ground
//     slope       ground block counts per slope band (|grad| of the ground
//                 height over +-2 blocks)
//     curvature   ground block counts per curvature class (mean height at +-8
//                 blocks minus the height: gully > 2, ridge < -2) and height band
//     gentleCurvature  the same over columns of slope <= 1.4 only, the ones
//                 gentle enough to hold snow
//     ridgeSign   the same per eroder ridge sign class (> 0.25 ridge,
//                 < -0.25 gully) at the lattice corner of the column's cell
//     curvatureByTemperature  columns, snow-block and stone ground per
//                 curvature class and bin of the lapse-corrected cell
//                 temperature at the ground (bins of 0.025 from -0.1), so
//                 gullies and ridges compare at the same climate
//     shore*      ground block counts of columns within 3 blocks of water and
//                 at most 6 above it, sea and river/lake, slope <= 1 and > 1
//     timing      terrain, structure and flora time per cube
// Runs synchronously on the calling thread. On failure returns false with a
// reason in Error.
bool WorldgenSurfaceWrite(const char *OutDir, const char *Name, int CenterX,
                          int CenterZ, int Tiles, char *Error, int ErrorSize);

#endif
