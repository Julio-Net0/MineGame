#ifndef AUTOMATION_SKYLIGHT_MAP_H
#define AUTOMATION_SKYLIGHT_MAP_H

#include "world/world.h"

#include <stdbool.h>

enum { SKYLIGHT_MAP_ERROR_CHARS = 160 };

// Diagnostic heatmaps of the loaded world's sky light around (CenterX,
// CenterY, CenterZ), written to OutDir:
//   <Name>_top.png       2 Radius square, one pixel per column: the light of
//                        the cell over the highest opaque block (ground under
//                        a canopy or a sea shows its shade);
//   <Name>_section_x.png the vertical slice z = CenterZ, 2 Radius wide and
//                        2 Radius tall around CenterY;
//   <Name>_section_z.png the slice x = CenterX.
// Air cells are grey from black (0) to white (15), water blue, see-through
// solids (leaves, glass) green, opaque blocks brown, unloaded positions dark
// red. Main thread only. False with Reason on failure.
bool SkyLightMapWrite(World *WorldVal, const char *OutDir, const char *Name,
                      int CenterX, int CenterY, int CenterZ, int Radius,
                      char *Reason, int ReasonSize);

#endif
