#include "world/surface.h"
#include "core/log.h"
#include "world/chunk.h"
#include "world/terrain_density.h"
#include "world/terrain_shape.h"
#include <math.h>
#include <stdbool.h>

enum {
  SPAWN_SEARCH_RADIUS = 256,
  SPAWN_DROP_HEIGHT = 3,
  // Macro search: square rings of this spacing around (0, 0), out to
  // SPAWN_MACRO_RINGS rings (32k blocks). Oceans cover about two thirds of the
  // world, so (0, 0) is usually at sea.
  SPAWN_MACRO_STEP = 256,
  SPAWN_MACRO_RINGS = 125
};

// Coast distance a macro candidate needs: well inside a continent, so the fine
// search around it lands on solid ground rather than a beach or a sea stack.
static const float SPAWN_PREFERRED_COAST = 300.0F;

// A column qualifies when its terrain top is above its water level. The
// preliminary surface is checked first: it is far cheaper, and a column whose
// 2D estimate lies under water is skipped without probing the 3D field.
static bool ColumnQualifies(int X, int Z, uint64_t Seed, int *OutTop) {
  int WaterLevel = GetColumnWaterLevel(X, Z, Seed);
  if (GetPreliminarySurface(X, Z, Seed) <= WaterLevel) {
    return false;
  }
  int Top = GetTerrainTop(X, Z, Seed);
  if (Top <= WaterLevel) {
    return false;
  }
  *OutTop = Top;
  return true;
}

typedef bool (*SpawnProbe)(int X, int Z, uint64_t Seed, void *Context);

// Walks ring Ring (Chebyshev radius Ring * Step around the centre) in a fixed
// order (top edge, right, bottom, left) and reports the first position the
// probe accepts.
static bool SearchRing(int CenterX, int CenterZ, int Ring, int Step,
                       uint64_t Seed, SpawnProbe Probe, void *Context) {
  if (Ring == 0) {
    return Probe(CenterX, CenterZ, Seed, Context);
  }
  int Side = 2 * Ring;
  int PosX = -Ring;
  int PosZ = -Ring;
  const int STEP_X[4] = {1, 0, -1, 0};
  const int STEP_Z[4] = {0, 1, 0, -1};

  for (int Edge = 0; Edge < 4; Edge++) {
    for (int Idx = 0; Idx < Side; Idx++) {
      if (Probe(CenterX + (PosX * Step), CenterZ + (PosZ * Step), Seed,
                Context)) {
        return true;
      }
      PosX += STEP_X[Edge];
      PosZ += STEP_Z[Edge];
    }
  }
  return false;
}

typedef struct {
  SpawnPoint *Out;
} FineContext;

static bool FineProbe(int X, int Z, uint64_t Seed, void *Context) {
  FineContext *Fine = (FineContext *)Context;
  int Top = 0;
  if (!ColumnQualifies(X, Z, Seed, &Top)) {
    return false;
  }
  Fine->Out->X = X;
  Fine->Out->Z = Z;
  Fine->Out->Surface = Top;
  return true;
}

// The first qualifying column in a block-by-block square spiral around the
// centre, out to SPAWN_SEARCH_RADIUS.
static bool FineSearch(int CenterX, int CenterZ, uint64_t Seed,
                       SpawnPoint *Out) {
  FineContext Fine = {.Out = Out};
  for (int Ring = 0; Ring <= SPAWN_SEARCH_RADIUS; Ring++) {
    if (SearchRing(CenterX, CenterZ, Ring, 1, Seed, FineProbe, &Fine)) {
      return true;
    }
  }
  return false;
}

typedef struct {
  SpawnPoint *Out;
  // Deepest-inland macro position seen, for when no candidate is preferred.
  int BestX;
  int BestZ;
  float BestCoast;
} MacroContext;

// A macro position is accepted when it lies well inland and the fine search
// around it finds dry ground.
static bool MacroProbe(int X, int Z, uint64_t Seed, void *Context) {
  MacroContext *Macro = (MacroContext *)Context;
  float Coast = SampleCoastDistance(X, Z, Seed);
  if (Coast > Macro->BestCoast) {
    Macro->BestCoast = Coast;
    Macro->BestX = X;
    Macro->BestZ = Z;
  }
  return Coast >= SPAWN_PREFERRED_COAST && FineSearch(X, Z, Seed, Macro->Out);
}

static SpawnPoint SearchSpawnColumn(uint64_t Seed) {
  SpawnPoint Spawn = {.X = 0, .Z = 0, .Surface = 0};

  bool Found = false;
  MacroContext Macro = {
      .Out = &Spawn, .BestX = 0, .BestZ = 0, .BestCoast = -INFINITY};
  for (int Ring = 0; Ring <= SPAWN_MACRO_RINGS && !Found; Ring++) {
    Found = SearchRing(0, 0, Ring, SPAWN_MACRO_STEP, Seed, MacroProbe, &Macro);
  }
  if (!Found) {
    Found = FineSearch(Macro.BestX, Macro.BestZ, Seed, &Spawn);
  }
  if (!Found) {
    // Only a world without land within 32k blocks gets here.
    LogError("SPAWN: no dry land found within %d blocks; spawning on the "
             "water at (0, 0)",
             SPAWN_MACRO_STEP * SPAWN_MACRO_RINGS);
    Spawn.X = 0;
    Spawn.Z = 0;
    Spawn.Surface = GetTerrainTop(0, 0, Seed);
  }

  int WaterLevel = GetColumnWaterLevel(Spawn.X, Spawn.Z, Seed);
  int Ground = (Spawn.Surface > WaterLevel) ? Spawn.Surface : WaterLevel;
  Spawn.FeetPosition = (Vec3){(float)Spawn.X,
                              (float)(Ground + SPAWN_DROP_HEIGHT),
                              (float)Spawn.Z};
  return Spawn;
}

// Startup, the server, and every script state dump ask for the spawn; the search
// is deterministic, so it runs once per seed. Only the main thread calls this.
SpawnPoint FindSpawnColumn(uint64_t Seed) {
  static bool SHasCached = false;
  static uint64_t SCachedSeed = 0;
  static SpawnPoint SCached;

  if (!SHasCached || SCachedSeed != Seed) {
    SCached = SearchSpawnColumn(Seed);
    SCachedSeed = Seed;
    SHasCached = true;
  }
  return SCached;
}
