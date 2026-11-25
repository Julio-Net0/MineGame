#include "server/light_selftest.h"

#include "core/log.h"
#include "net/protocol.h"
#include "platform/os_time.h"
#include "world/block_system.h"
#include "world/chunk.h"
#include "world/chunk_snapshot.h"
#include "world/sky_light.h"
#include "world/world.h"

#include <stdlib.h>
#include <string.h>

// Scenes are built in a 3x3 block of chunk columns (X and Z -1..1, blocks
// -16..31) three layers tall (Y 0..2, blocks 0..47). The reference solver
// covers one more layer above, where the open sky over the columns lies.
enum {
  REGION_LO = -1,
  REGION_COLUMNS = 3,
  REGION_LAYERS = 3,
  REGION_CHUNKS = REGION_COLUMNS * REGION_COLUMNS * REGION_LAYERS,
  GRID_XZ = REGION_COLUMNS * CHUNK_SIZE,
  GRID_Y = (REGION_LAYERS + 1) * CHUNK_SIZE,
  REGION_Y = REGION_LAYERS * CHUNK_SIZE,
  ORIGIN_XZ = REGION_LO * CHUNK_SIZE,
  GROUND_TOP = 16,
  ROOF_Y = 40,
  ROOF_EDGE = 8,
  HOLE = 8,
  // The canopy scene: a trunk at (4, 4) under an 11x11 three-layer canopy and
  // a 5x5 crown, the canopy crossing the X = 0 and Z = 0 chunk planes.
  TREE_AT = 4,
  TRUNK_TOP = 19,
  CANOPY_LO_XZ = -1,
  CANOPY_HI_XZ = 9,
  CANOPY_LO_Y = 20,
  CANOPY_HI_Y = 22,
  CROWN_LO = 2,
  CROWN_HI = 6,
  CROWN_Y = 23,
  OPEN_GROUND = 25,
  UNDER_CANOPY_MIN = 6,
  UNDER_CANOPY_MAX = 11,
  CROWN_LIGHT = 14,
  // The water scene: a sea from the floor up to the top of layer 1.
  SEA_FLOOR = 4,
  SEA_TOP = 31,
  SEA_SURFACE_LIGHT = 13,
  WATER_DIM = 2,
  PROBE = 8,
  // The cave scene: a box of air under 14 blocks of rock, opened by a 2x2
  // shaft to the sky.
  CAVE_LO_XZ = -10,
  CAVE_HI_XZ = 20,
  CAVE_LO_Y = 18,
  CAVE_HI_Y = 26,
  SHAFT_LO = 5,
  SHAFT_HI = 6,
  ROCK_TOP = 39,
  RANDOM_EDITS = 300,
  RANDOM_CHECK_EVERY = 50,
  EDIT_LO_Y = 12,
  EDIT_SPAN_Y = 34,
  EDIT_KINDS = 5,
  MAX_REPORTED = 6,
  // Real terrain.
  REAL_MOVE_BLOCKS = 160,
  REAL_SHAFT_DEPTH = 6,
  REAL_ROOF_HALF = 3,
  REAL_ROOF_LIFT = 4,
  SETTLE_TIMEOUT_SECONDS = 120,
  FACE_NEIGHBOURS = 6,
  // The chunks the eviction check puts back.
  RETURNING_CHUNKS = 5
};

#define LCG_MULTIPLIER 1664525U
#define LCG_INCREMENT 1013904223U
#define LCG_SHIFT 8U
#define RANDOM_EDIT_SEED 7U
#define MILLIS_PER_SECOND 1000.0
#define SECONDS_TO_MICROS 1.0e6
#define BYTES_PER_MB (1024.0 * 1024.0)
#define PERCENT 100.0

typedef enum {
  SCENE_OPEN = 0,
  SCENE_ROOF_X,
  SCENE_ROOF_Z,
  SCENE_LID,
  SCENE_LID_SHORT,
  SCENE_CANOPY,
  SCENE_WATER,
  SCENE_CAVE
} SceneKind;

typedef enum { ORDER_TOP_DOWN = 0, ORDER_BOTTOM_UP, ORDER_SHUFFLED } BuildOrder;

typedef struct {
  BlockID Stone;
  BlockID Grass;
  BlockID Water;
  BlockID Leaves;
  BlockID Glass;
  BlockID Log;
} LightBlocks;

static const int STEPS[FACE_NEIGHBOURS][3] = {{-1, 0, 0}, {1, 0, 0},  {0, -1, 0},
                                              {0, 1, 0},  {0, 0, -1}, {0, 0, 1}};

static bool Check(bool Condition, const char *What) {
  if (!Condition) {
    LogError("LIGHT_TEST: FAIL %s", What);
  }
  return Condition;
}

static void Ok(const char *What) { LogInfo("LIGHT_TEST: ok %s", What); }

static bool ResolveOne(const char *Name, BlockID *Out) {
  int Id = GetBlockIdByName(Name);
  if (Id <= 0) {
    LogError("LIGHT_TEST: FAIL block \"%s\" is not registered", Name);
    return false;
  }
  *Out = (BlockID)Id;
  return true;
}

static bool ResolveBlocks(LightBlocks *Out) {
  return ResolveOne("Stone", &Out->Stone) && ResolveOne("Grass", &Out->Grass) &&
         ResolveOne("Water", &Out->Water) && ResolveOne("Leaves", &Out->Leaves) &&
         ResolveOne("Glass", &Out->Glass) && ResolveOne("Oak", &Out->Log);
}

static uint32_t NextRandom(uint32_t *State) {
  *State = (*State * LCG_MULTIPLIER) + LCG_INCREMENT;
  return *State >> LCG_SHIFT;
}

static bool InRange(int Value, int Lo, int Hi) { return Value >= Lo && Value <= Hi; }

// --- scenes --------------------------------------------------------------------

static BlockID CanopyBlock(const LightBlocks *B, int X, int Y, int Z) {
  if (Y < GROUND_TOP) {
    return (Y == GROUND_TOP - 1) ? B->Grass : B->Stone;
  }
  if (X == TREE_AT && Z == TREE_AT && Y <= TRUNK_TOP) {
    return B->Log;
  }
  if (InRange(X, CANOPY_LO_XZ, CANOPY_HI_XZ) && InRange(Z, CANOPY_LO_XZ, CANOPY_HI_XZ) &&
      InRange(Y, CANOPY_LO_Y, CANOPY_HI_Y)) {
    return B->Leaves;
  }
  if (InRange(X, CROWN_LO, CROWN_HI) && InRange(Z, CROWN_LO, CROWN_HI) && Y == CROWN_Y) {
    return B->Leaves;
  }
  return BLOCK_ID_AIR;
}

static BlockID CaveBlock(const LightBlocks *B, int X, int Y, int Z) {
  if (Y > ROCK_TOP) {
    return BLOCK_ID_AIR;
  }
  if (InRange(X, CAVE_LO_XZ, CAVE_HI_XZ) && InRange(Z, CAVE_LO_XZ, CAVE_HI_XZ) &&
      InRange(Y, CAVE_LO_Y, CAVE_HI_Y)) {
    return BLOCK_ID_AIR;
  }
  if (InRange(X, SHAFT_LO, SHAFT_HI) && InRange(Z, SHAFT_LO, SHAFT_HI) && Y > CAVE_HI_Y) {
    return BLOCK_ID_AIR;
  }
  return B->Stone;
}

static BlockID SceneBlock(const LightBlocks *B, SceneKind Kind, int X, int Y, int Z) {
  switch (Kind) {
  case SCENE_ROOF_X:
    if (Y == ROOF_Y && X < ROOF_EDGE) {
      return B->Stone;
    }
    break;
  case SCENE_ROOF_Z:
    if (Y == ROOF_Y && Z < ROOF_EDGE) {
      return B->Stone;
    }
    break;
  case SCENE_LID:
  case SCENE_LID_SHORT:
    if (Y == ROOF_Y && !(X == HOLE && Z == HOLE)) {
      return B->Stone;
    }
    break;
  case SCENE_CANOPY:
    return CanopyBlock(B, X, Y, Z);
  case SCENE_WATER:
    if (Y < SEA_FLOOR) {
      return B->Stone;
    }
    return (Y <= SEA_TOP) ? B->Water : BLOCK_ID_AIR;
  case SCENE_CAVE:
    return CaveBlock(B, X, Y, Z);
  case SCENE_OPEN:
  default:
    break;
  }
  return (Y < GROUND_TOP) ? B->Stone : BLOCK_ID_AIR;
}

// The short lid scene leaves the top of one corner column out, so the chunks
// beside it see open sky through their side.
static bool SceneSkips(SceneKind Kind, int ChunkX, int ChunkY, int ChunkZ) {
  return Kind == SCENE_LID_SHORT && ChunkX == 1 && ChunkY == REGION_LAYERS - 1 &&
         ChunkZ == 1;
}

static Chunk *AddSceneChunk(World *WorldVal, const LightBlocks *B, SceneKind Kind,
                            int ChunkX, int ChunkY, int ChunkZ) {
  Chunk *ChunkVal = WorldInsertChunk(WorldVal, ChunkX, ChunkY, ChunkZ);
  if (ChunkVal == (Chunk *)0 || !ChunkBeginFill(ChunkVal)) {
    return (Chunk *)0;
  }
  int Solid = 0;
  for (int X = 0; X < CHUNK_SIZE; X++) {
    for (int Y = 0; Y < CHUNK_SIZE; Y++) {
      for (int Z = 0; Z < CHUNK_SIZE; Z++) {
        BlockID Id = SceneBlock(B, Kind, (ChunkX * CHUNK_SIZE) + X,
                                (ChunkY * CHUNK_SIZE) + Y, (ChunkZ * CHUNK_SIZE) + Z);
        (*ChunkVal->Blocks)[X][Y][Z] = Id;
        Solid += (Id != BLOCK_ID_AIR) ? 1 : 0;
      }
    }
  }
  ChunkVal->SolidBlockCount = Solid;
  ChunkEndFill(ChunkVal);
  memset(ChunkVal->BiomeMap, 0, sizeof(ChunkVal->BiomeMap));
  WorldCommitChunk(WorldVal, ChunkVal);
  return ChunkVal;
}

static void RegionChunk(int Index, int *OutX, int *OutY, int *OutZ) {
  *OutY = Index / (REGION_COLUMNS * REGION_COLUMNS);
  int Column = Index % (REGION_COLUMNS * REGION_COLUMNS);
  *OutX = REGION_LO + (Column / REGION_COLUMNS);
  *OutZ = REGION_LO + (Column % REGION_COLUMNS);
}

static void MakeOrder(BuildOrder Order, int Out[REGION_CHUNKS]) {
  for (int Idx = 0; Idx < REGION_CHUNKS; Idx++) {
    // Region index 0 is the lowest layer, so top-down walks it backwards.
    Out[Idx] = (Order == ORDER_TOP_DOWN) ? REGION_CHUNKS - 1 - Idx : Idx;
  }
  if (Order != ORDER_SHUFFLED) {
    return;
  }
  uint32_t State = 1U;
  for (int Idx = REGION_CHUNKS - 1; Idx > 0; Idx--) {
    int Pick = (int)(NextRandom(&State) % (uint32_t)(Idx + 1));
    int Swap = Out[Idx];
    Out[Idx] = Out[Pick];
    Out[Pick] = Swap;
  }
}

static bool BuildScene(World *WorldVal, const LightBlocks *B, SceneKind Kind,
                       BuildOrder Order) {
  int Sequence[REGION_CHUNKS];
  MakeOrder(Order, Sequence);
  for (int Idx = 0; Idx < REGION_CHUNKS; Idx++) {
    int X = 0;
    int Y = 0;
    int Z = 0;
    RegionChunk(Sequence[Idx], &X, &Y, &Z);
    if (SceneSkips(Kind, X, Y, Z)) {
      continue;
    }
    if (AddSceneChunk(WorldVal, B, Kind, X, Y, Z) == (Chunk *)0) {
      return Check(false, "scene chunk allocation");
    }
  }
  return true;
}

static bool ResetWorld(World *WorldVal) {
  DestroyWorld(WorldVal);
  InitWorld(WorldVal);
  return Check(WorldVal->SkyLight != (SkyLightEngine *)0, "sky light engine allocation");
}

// --- reading the region ------------------------------------------------------------

static int RegionIndex(int GridX, int GridY, int GridZ) {
  return (((GridX * REGION_Y) + GridY) * GRID_XZ) + GridZ;
}

static unsigned LightAt(World *WorldVal, int X, int Y, int Z) {
  return GetSkyLightFromWorld(WorldVal, X, Y, Z);
}

static void CaptureRegion(World *WorldVal, uint8_t *Out) {
  for (int Gx = 0; Gx < GRID_XZ; Gx++) {
    for (int Gy = 0; Gy < REGION_Y; Gy++) {
      for (int Gz = 0; Gz < GRID_XZ; Gz++) {
        Out[RegionIndex(Gx, Gy, Gz)] =
            (uint8_t)LightAt(WorldVal, ORIGIN_XZ + Gx, Gy, ORIGIN_XZ + Gz);
      }
    }
  }
}

static int CountDifferences(const uint8_t *A, const uint8_t *B, const char *What) {
  int Differences = 0;
  for (int Gx = 0; Gx < GRID_XZ; Gx++) {
    for (int Gy = 0; Gy < REGION_Y; Gy++) {
      for (int Gz = 0; Gz < GRID_XZ; Gz++) {
        int Idx = RegionIndex(Gx, Gy, Gz);
        if (A[Idx] == B[Idx]) {
          continue;
        }
        if (Differences < MAX_REPORTED) {
          LogError("LIGHT_TEST: %s differs at (%d, %d, %d): %u vs %u", What,
                   ORIGIN_XZ + Gx, Gy, ORIGIN_XZ + Gz, (unsigned)A[Idx],
                   (unsigned)B[Idx]);
        }
        Differences++;
      }
    }
  }
  return Differences;
}

// --- reference solver --------------------------------------------------------------
//
// The same rules (SkyLightContribution) relaxed over the whole grid until
// nothing changes, with no queues, readiness or face bookkeeping: absent
// positions are fixed open sky (15) or rock (0) by the world's own reading,
// and everything beside the grid's columns is dark.

typedef struct {
  uint8_t Opacity[GRID_XZ][GRID_Y][GRID_XZ];
  uint8_t Light[GRID_XZ][GRID_Y][GRID_XZ];
  uint8_t Fixed[GRID_XZ][GRID_Y][GRID_XZ];
} ReferenceGrid;

static int FloorDiv(int Value) {
  int Quotient = Value / CHUNK_SIZE;
  if ((Value % CHUNK_SIZE) != 0 && Value < 0) {
    Quotient--;
  }
  return Quotient;
}

static void BuildReference(World *WorldVal, ReferenceGrid *Grid) {
  for (int Gx = 0; Gx < GRID_XZ; Gx++) {
    for (int Gy = 0; Gy < GRID_Y; Gy++) {
      for (int Gz = 0; Gz < GRID_XZ; Gz++) {
        int X = ORIGIN_XZ + Gx;
        int Z = ORIGIN_XZ + Gz;
        int Cx = FloorDiv(X);
        int Cy = FloorDiv(Gy);
        int Cz = FloorDiv(Z);
        const Chunk *ChunkVal = GetChunkFromWorld(WorldVal, Cx, Cy, Cz);
        if (ChunkVal != (const Chunk *)0) {
          BlockID Id = ChunkGetLocal(ChunkVal, X - (Cx * CHUNK_SIZE),
                                     Gy - (Cy * CHUNK_SIZE), Z - (Cz * CHUNK_SIZE));
          Grid->Opacity[Gx][Gy][Gz] = (uint8_t)SkyLightOpacity(Id);
          Grid->Light[Gx][Gy][Gz] = 0;
          Grid->Fixed[Gx][Gy][Gz] = 0;
          continue;
        }
        bool Sky = WorldIsUnloadedSky(WorldVal, Cx, Cy, Cz);
        Grid->Opacity[Gx][Gy][Gz] =
            Sky ? (uint8_t)SKY_LIGHT_OPACITY_CLEAR : (uint8_t)SKY_LIGHT_OPACITY_OPAQUE;
        Grid->Light[Gx][Gy][Gz] = Sky ? (uint8_t)SKY_LIGHT_FULL : 0U;
        Grid->Fixed[Gx][Gy][Gz] = 1;
      }
    }
  }
}

static void SolveReference(ReferenceGrid *Grid) {
  bool Changed = true;
  while (Changed) {
    Changed = false;
    // Top down, so a beam crosses the whole grid in one sweep.
    for (int Gy = GRID_Y - 1; Gy >= 0; Gy--) {
      for (int Gx = 0; Gx < GRID_XZ; Gx++) {
        for (int Gz = 0; Gz < GRID_XZ; Gz++) {
          if (Grid->Fixed[Gx][Gy][Gz] != 0U) {
            continue;
          }
          unsigned Opacity = Grid->Opacity[Gx][Gy][Gz];
          unsigned Best = Grid->Light[Gx][Gy][Gz];
          for (int Step = 0; Step < FACE_NEIGHBOURS; Step++) {
            int Nx = Gx + STEPS[Step][0];
            int Ny = Gy + STEPS[Step][1];
            int Nz = Gz + STEPS[Step][2];
            if (Nx < 0 || Nx >= GRID_XZ || Ny < 0 || Ny >= GRID_Y || Nz < 0 ||
                Nz >= GRID_XZ) {
              continue;
            }
            unsigned Value = SkyLightContribution(Grid->Light[Nx][Ny][Nz], Opacity,
                                                  STEPS[Step][1] > 0);
            Best = (Value > Best) ? Value : Best;
          }
          if (Best > Grid->Light[Gx][Gy][Gz]) {
            Grid->Light[Gx][Gy][Gz] = (uint8_t)Best;
            Changed = true;
          }
        }
      }
    }
  }
}

// Every lit cell of the region against the reference solution.
static bool MatchesReference(World *WorldVal, ReferenceGrid *Grid, const char *What) {
  BuildReference(WorldVal, Grid);
  SolveReference(Grid);
  int Differences = 0;
  int Checked = 0;
  for (int Gx = 0; Gx < GRID_XZ; Gx++) {
    for (int Gy = 0; Gy < REGION_Y; Gy++) {
      for (int Gz = 0; Gz < GRID_XZ; Gz++) {
        if (Grid->Fixed[Gx][Gy][Gz] != 0U) {
          continue;
        }
        Checked++;
        unsigned Engine = LightAt(WorldVal, ORIGIN_XZ + Gx, Gy, ORIGIN_XZ + Gz);
        if (Engine == Grid->Light[Gx][Gy][Gz]) {
          continue;
        }
        if (Differences < MAX_REPORTED) {
          LogError("LIGHT_TEST: %s: (%d, %d, %d) engine %u, reference %u", What,
                   ORIGIN_XZ + Gx, Gy, ORIGIN_XZ + Gz, Engine,
                   (unsigned)Grid->Light[Gx][Gy][Gz]);
        }
        Differences++;
      }
    }
  }
  if (Differences > 0) {
    LogError("LIGHT_TEST: FAIL %s: %d of %d cells differ from the reference", What,
             Differences, Checked);
    return false;
  }
  return Checked > 0;
}

// Relighting from scratch, in either slot order, must give the same field.
static bool MatchesRelight(World *WorldVal, uint8_t *Before, uint8_t *After,
                           const char *What) {
  CaptureRegion(WorldVal, Before);
  bool Passed = true;
  for (int Pass = 0; Pass < 2 && Passed; Pass++) {
    SkyLightRelightAll(WorldVal, Pass == 1);
    CaptureRegion(WorldVal, After);
    Passed = CountDifferences(Before, After, What) == 0;
  }
  return Check(Passed, What);
}

// --- scene checks ----------------------------------------------------------------

typedef struct {
  World *WorldVal;
  ReferenceGrid *Grid;
  // First holds a field a check returns to; Second and Third are scratch.
  uint8_t *First;
  uint8_t *Second;
  uint8_t *Third;
  LightBlocks Blocks;
} LightTest;

// Built in two orders, both matching the reference and each other.
static bool CheckScene(LightTest *T, SceneKind Kind, const char *Name) {
  if (!ResetWorld(T->WorldVal) ||
      !BuildScene(T->WorldVal, &T->Blocks, Kind, ORDER_BOTTOM_UP)) {
    return false;
  }
  if (!Check(MatchesReference(T->WorldVal, T->Grid, Name), Name)) {
    return false;
  }
  CaptureRegion(T->WorldVal, T->First);
  if (!ResetWorld(T->WorldVal) ||
      !BuildScene(T->WorldVal, &T->Blocks, Kind, ORDER_SHUFFLED)) {
    return false;
  }
  CaptureRegion(T->WorldVal, T->Second);
  return Check(CountDifferences(T->First, T->Second, Name) == 0,
               "bottom-up and shuffled chunk arrival give the same light");
}

static bool TestOpenSky(LightTest *T) {
  if (!CheckScene(T, SCENE_OPEN, "open sky")) {
    return false;
  }
  World *WorldVal = T->WorldVal;
  bool Passed = true;
  for (int X = ORIGIN_XZ; X < ORIGIN_XZ + GRID_XZ && Passed; X++) {
    for (int Z = ORIGIN_XZ; Z < ORIGIN_XZ + GRID_XZ && Passed; Z++) {
      for (int Y = 0; Y < REGION_Y && Passed; Y++) {
        unsigned Expected = (Y < GROUND_TOP) ? 0U : (unsigned)SKY_LIGHT_FULL;
        Passed = LightAt(WorldVal, X, Y, Z) == Expected;
      }
    }
  }
  SkyLightStats Stats;
  SkyLightGetStats(WorldVal, &Stats);
  Passed = Check(Passed, "open sky is 15 down to the ground, rock 0") &&
           Check(Stats.ReadyChunks == REGION_CHUNKS && Stats.ArrayChunks == 0 &&
                     Stats.HeapBytes == 0U,
                 "uniform sky and rock chunks hold no light array") &&
           Check(LightAt(WorldVal, 0, REGION_Y, 0) == SKY_LIGHT_FULL &&
                     LightAt(WorldVal, 0, -1, 0) == 0U,
                 "unloaded sky above reads 15, unloaded rock below 0");
  if (Passed) {
    Ok("open sky: 15 to the ground, 0 underground, 27 chunks uniform (0 heap bytes)");
  }
  return Passed;
}

static bool TestRoofs(LightTest *T) {
  if (!CheckScene(T, SCENE_ROOF_X, "roof along X")) {
    return false;
  }
  World *WorldVal = T->WorldVal;
  // Under the roof the light is what reaches sideways from its open edge:
  // 15 at the edge column, one less per block, across X = 0 and both layers.
  bool Passed = true;
  for (int X = ORIGIN_XZ; X <= ROOF_EDGE && Passed; X++) {
    int Expected = SKY_LIGHT_FULL - (ROOF_EDGE - X);
    Expected = (Expected > 0) ? Expected : 0;
    for (int Y = GROUND_TOP; Y < ROOF_Y && Passed; Y++) {
      Passed = LightAt(WorldVal, X, Y, PROBE) == (unsigned)Expected;
    }
  }
  if (!Check(Passed, "roof falloff 15, 14, ... 0 across the X and Y chunk planes")) {
    return false;
  }
  if (!CheckScene(T, SCENE_ROOF_Z, "roof along Z")) {
    return false;
  }
  for (int Z = ORIGIN_XZ; Z <= ROOF_EDGE && Passed; Z++) {
    int Expected = SKY_LIGHT_FULL - (ROOF_EDGE - Z);
    Expected = (Expected > 0) ? Expected : 0;
    Passed = LightAt(WorldVal, PROBE, GROUND_TOP + 1, Z) == (unsigned)Expected;
  }
  if (!Check(Passed, "roof falloff across the Z chunk plane")) {
    return false;
  }
  if (!CheckScene(T, SCENE_LID, "lid with a hole")) {
    return false;
  }
  // A one-block hole: the beam reaches the ground and spreads by Manhattan
  // distance from it, into every neighbouring chunk.
  for (int X = ORIGIN_XZ; X < ORIGIN_XZ + GRID_XZ && Passed; X++) {
    for (int Z = ORIGIN_XZ; Z < ORIGIN_XZ + GRID_XZ && Passed; Z++) {
      int Distance = abs(X - HOLE) + abs(Z - HOLE);
      int Expected = SKY_LIGHT_FULL - Distance;
      Expected = (Expected > 0) ? Expected : 0;
      Passed = LightAt(WorldVal, X, GROUND_TOP, Z) == (unsigned)Expected &&
               LightAt(WorldVal, X, ROOF_Y - 1, Z) == (unsigned)Expected;
    }
  }
  if (!Check(Passed, "lid hole: full beam down, Manhattan falloff around it")) {
    return false;
  }
  if (!CheckScene(T, SCENE_LID_SHORT, "lid beside open sky")) {
    return false;
  }
  // The missing corner chunk is open sky: the chunks beside it are lit 14
  // through their side faces under the lid.
  Passed = LightAt(WorldVal, CHUNK_SIZE - 1, ROOF_Y - 1, CHUNK_SIZE + 2) ==
               (unsigned)SKY_LIGHT_FULL - 1U &&
           LightAt(WorldVal, CHUNK_SIZE + 2, ROOF_Y - 1, CHUNK_SIZE - 1) ==
               (unsigned)SKY_LIGHT_FULL - 1U;
  if (Check(Passed, "open sky beside a short column lights its neighbours' sides")) {
    Ok("roofs and lids: exact falloff across X, Y and Z chunk planes, sky through "
       "a side face; 4 scenes match the reference in two arrival orders");
  }
  return Passed;
}

static bool TestCanopy(LightTest *T) {
  if (!CheckScene(T, SCENE_CANOPY, "tree canopy")) {
    return false;
  }
  World *WorldVal = T->WorldVal;
  unsigned Open = LightAt(WorldVal, OPEN_GROUND, GROUND_TOP, OPEN_GROUND);
  unsigned Under = LightAt(WorldVal, TREE_AT, GROUND_TOP, TREE_AT + 1);
  unsigned Crown = LightAt(WorldVal, TREE_AT, CROWN_Y, TREE_AT);
  bool Passed =
      Check(Open == SKY_LIGHT_FULL, "open grass beside the tree is 15") &&
      Check(Under >= UNDER_CANOPY_MIN && Under <= UNDER_CANOPY_MAX,
            "grass under the canopy is shaded to 6..11") &&
      Check(Crown == CROWN_LIGHT, "the top leaves take 14");
  if (Passed) {
    LogInfo("LIGHT_TEST: ok canopy: open ground %u, under the canopy %u, crown %u",
            Open, Under, Crown);
  }
  return Passed;
}

static bool TestWater(LightTest *T) {
  if (!CheckScene(T, SCENE_WATER, "deep water")) {
    return false;
  }
  World *WorldVal = T->WorldVal;
  bool Passed = true;
  unsigned Previous = SKY_LIGHT_FULL;
  for (int Y = SEA_TOP; Y >= SEA_FLOOR && Passed; Y--) {
    int Expected = SEA_SURFACE_LIGHT - (WATER_DIM * (SEA_TOP - Y));
    Expected = (Expected > 0) ? Expected : 0;
    unsigned Light = LightAt(WorldVal, PROBE, Y, PROBE);
    Passed = Light == (unsigned)Expected && Light <= Previous;
    Previous = Light;
  }
  if (Check(Passed, "water: 13 at the surface, two less per block, dark below")) {
    Ok("water: surface 13, -2 per block of depth, 0 from 7 blocks down");
  }
  return Passed;
}

// --- edits -----------------------------------------------------------------------

static void SetBlock(World *WorldVal, int X, int Y, int Z, BlockID Id) {
  SetBlockInWorld(WorldVal, (Vec3){(float)X, (float)Y, (float)Z}, Id);
}

static void SetShaftTop(World *WorldVal, BlockID Id) {
  for (int X = SHAFT_LO; X <= SHAFT_HI; X++) {
    for (int Z = SHAFT_LO; Z <= SHAFT_HI; Z++) {
      SetBlock(WorldVal, X, ROCK_TOP, Z, Id);
    }
  }
}

static int CountLitCave(World *WorldVal) {
  int Lit = 0;
  for (int X = CAVE_LO_XZ; X <= CAVE_HI_XZ; X++) {
    for (int Z = CAVE_LO_XZ; Z <= CAVE_HI_XZ; Z++) {
      for (int Y = CAVE_LO_Y; Y <= CAVE_HI_Y; Y++) {
        Lit += (LightAt(WorldVal, X, Y, Z) > 0U) ? 1 : 0;
      }
    }
  }
  return Lit;
}

static bool TestEdits(LightTest *T) {
  if (!CheckScene(T, SCENE_CAVE, "cave under a shaft")) {
    return false;
  }
  World *WorldVal = T->WorldVal;
  SkyLightStats Built;
  SkyLightGetStats(WorldVal, &Built);
  CaptureRegion(WorldVal, T->First);
  int LitBefore = CountLitCave(WorldVal);

  // Roofing the shaft over darkens the whole cave (the removal flood).
  SetShaftTop(WorldVal, T->Blocks.Stone);
  int LitRoofed = CountLitCave(WorldVal);
  bool Passed =
      Check(LitBefore > 0 && LitRoofed == 0, "roofing the shaft darkens the cave") &&
      Check(MatchesReference(WorldVal, T->Grid, "after roofing"), "roofed cave") &&
      MatchesRelight(WorldVal, T->Second, T->Third, "roofed cave equals a relight");
  if (!Passed) {
    return false;
  }

  // Breaking one block of the roof lets the beam back in (the light flood).
  SetBlock(WorldVal, SHAFT_LO, ROCK_TOP, SHAFT_LO, BLOCK_ID_AIR);
  int LitHole = CountLitCave(WorldVal);
  Passed = Check(LitHole > 0, "a hole in the roof relights the cave") &&
           Check(MatchesReference(WorldVal, T->Grid, "after the hole"), "holed roof") &&
           MatchesRelight(WorldVal, T->Second, T->Third, "holed roof equals a relight");
  if (!Passed) {
    return false;
  }

  // Back to the scene as built: identical light, arrays compacted again.
  SetShaftTop(WorldVal, BLOCK_ID_AIR);
  CaptureRegion(WorldVal, T->Second);
  SkyLightStats Restored;
  SkyLightGetStats(WorldVal, &Restored);
  if (!Check(CountDifferences(T->First, T->Second, "restored shaft") == 0 &&
                 Restored.ArrayChunks == Built.ArrayChunks,
             "undoing the edits restores the light and the uniform chunks")) {
    return false;
  }
  CaptureRegion(WorldVal, T->First);

  // Random edits of every opacity class, checked against the reference.
  static const int KINDS = EDIT_KINDS;
  BlockID Kinds[EDIT_KINDS] = {BLOCK_ID_AIR, T->Blocks.Stone, T->Blocks.Leaves,
                               T->Blocks.Water, T->Blocks.Glass};
  uint32_t State = RANDOM_EDIT_SEED;
  for (int Edit = 1; Edit <= RANDOM_EDITS && Passed; Edit++) {
    int X = ORIGIN_XZ + (int)(NextRandom(&State) % (uint32_t)GRID_XZ);
    int Y = EDIT_LO_Y + (int)(NextRandom(&State) % (uint32_t)EDIT_SPAN_Y);
    int Z = ORIGIN_XZ + (int)(NextRandom(&State) % (uint32_t)GRID_XZ);
    SetBlock(WorldVal, X, Y, Z, Kinds[NextRandom(&State) % (uint32_t)KINDS]);
    if (Edit % RANDOM_CHECK_EVERY == 0) {
      Passed = MatchesReference(WorldVal, T->Grid, "random edits");
    }
  }
  Passed = Check(Passed, "300 random edits match the reference every 50") &&
           MatchesRelight(WorldVal, T->Second, T->Third,
                          "random edits equal a relight in both slot orders");
  if (Passed) {
    LogInfo("LIGHT_TEST: ok edits: roof darkens %d lit cave cells to 0, a 1-block "
            "hole relights %d, undo restores the field and %d arrays; 300 random "
            "edits match the reference and a fresh relight",
            LitBefore, LitHole, Built.ArrayChunks);
  }
  return Passed;
}

// --- loaded set changes ------------------------------------------------------------

static bool TestEvictions(LightTest *T) {
  if (!CheckScene(T, SCENE_LID, "lid for evictions")) {
    return false;
  }
  World *WorldVal = T->WorldVal;
  CaptureRegion(WorldVal, T->First);
  // A column's top chunk: its place becomes open sky.
  bool Passed =
      Check(WorldEvictChunk(WorldVal, 0, REGION_LAYERS - 1, 0), "evict a column top") &&
      Check(MatchesReference(WorldVal, T->Grid, "top evicted"), "top evicted") &&
      // A chunk under the top of its column: rock now.
      Check(WorldEvictChunk(WorldVal, 1, 1, 1), "evict a chunk under its column top") &&
      Check(MatchesReference(WorldVal, T->Grid, "middle evicted"), "middle evicted") &&
      // A whole column: dark beside the chunks next to it.
      Check(WorldEvictChunk(WorldVal, REGION_LO, 2, REGION_LO) &&
                WorldEvictChunk(WorldVal, REGION_LO, 1, REGION_LO) &&
                WorldEvictChunk(WorldVal, REGION_LO, 0, REGION_LO),
            "evict a whole column") &&
      Check(MatchesReference(WorldVal, T->Grid, "column evicted"), "column evicted");
  if (!Passed) {
    return false;
  }
  Passed = MatchesRelight(WorldVal, T->Second, T->Third,
                          "after evictions equals a relight");
  // Everything back, in another order: the field as first built.
  static const int RETURNING[RETURNING_CHUNKS][3] = {
      {REGION_LO, 1, REGION_LO}, {1, 1, 1}, {REGION_LO, 0, REGION_LO},
      {0, REGION_LAYERS - 1, 0}, {REGION_LO, 2, REGION_LO}};
  for (int Idx = 0; Idx < RETURNING_CHUNKS && Passed; Idx++) {
    Passed = Check(AddSceneChunk(WorldVal, &T->Blocks, SCENE_LID, RETURNING[Idx][0],
                                 RETURNING[Idx][1], RETURNING[Idx][2]) != (Chunk *)0,
                   "chunk re-inserted");
  }
  if (!Passed) {
    return false;
  }
  CaptureRegion(WorldVal, T->Second);
  Passed = Check(CountDifferences(T->First, T->Second, "re-inserted") == 0,
                 "re-inserting the evicted chunks restores the field exactly") &&
           Check(MatchesReference(WorldVal, T->Grid, "re-inserted"), "re-inserted");
  if (Passed) {
    Ok("evictions (column top -> sky, middle -> rock, whole column -> dark) match "
       "the reference and a relight; re-inserting restores the field");
  }
  return Passed;
}

// --- snapshots -------------------------------------------------------------------

// Whether the mesher ever captures the chunk: one with nothing solid and no
// unloaded rock beside it is resolved as empty first, and the capture itself
// skips gathering for it.
static bool MesherCaptures(World *WorldVal, const Chunk *ChunkVal) {
  return !(ChunkVal->IsUniform && ChunkVal->UniformBlockId == BLOCK_ID_AIR &&
           WorldUnloadedRockFaces(WorldVal, ChunkVal->ChunkX, ChunkVal->ChunkY,
                                  ChunkVal->ChunkZ) == 0U);
}

static int SnapshotMismatches(World *WorldVal, const Chunk *ChunkVal,
                              const ChunkSnapshot *Snap) {
  int Mismatches = 0;
  for (int X = -1; X <= CHUNK_SIZE; X++) {
    for (int Y = -1; Y <= CHUNK_SIZE; Y++) {
      for (int Z = -1; Z <= CHUNK_SIZE; Z++) {
        unsigned Live = LightAt(WorldVal, (ChunkVal->ChunkX * CHUNK_SIZE) + X,
                                (ChunkVal->ChunkY * CHUNK_SIZE) + Y,
                                (ChunkVal->ChunkZ * CHUNK_SIZE) + Z);
        unsigned Captured = SnapshotSkyLightAt(Snap, X, Y, Z);
        if (Captured == Live) {
          continue;
        }
        if (Mismatches < MAX_REPORTED) {
          LogError("LIGHT_TEST: snapshot of (%d, %d, %d) local (%d, %d, %d): %u, live %u",
                   ChunkVal->ChunkX, ChunkVal->ChunkY, ChunkVal->ChunkZ, X, Y, Z,
                   Captured, Live);
        }
        Mismatches++;
      }
    }
  }
  return Mismatches;
}

static bool TestSnapshots(LightTest *T) {
  if (!CheckScene(T, SCENE_LID_SHORT, "snapshot scene")) {
    return false;
  }
  World *WorldVal = T->WorldVal;
  ChunkSnapshot *Snap = (ChunkSnapshot *)malloc(sizeof(ChunkSnapshot));
  if (!Check(Snap != (ChunkSnapshot *)0, "snapshot allocation")) {
    return false;
  }
  int Mismatches = 0;
  int Captured = 0;
  int Empty = 0;
  for (int Idx = 0; Idx < REGION_CHUNKS; Idx++) {
    int Cx = 0;
    int Cy = 0;
    int Cz = 0;
    RegionChunk(Idx, &Cx, &Cy, &Cz);
    const Chunk *ChunkVal = GetChunkFromWorld(WorldVal, Cx, Cy, Cz);
    if (ChunkVal == (const Chunk *)0) {
      continue;
    }
    if (!MesherCaptures(WorldVal, ChunkVal)) {
      Empty++;
      continue;
    }
    CaptureChunkSnapshot(WorldVal, ChunkVal, Snap);
    Captured++;
    Mismatches += SnapshotMismatches(WorldVal, ChunkVal, Snap);
  }
  // Margin readings: rock under the lowest layer, sky over a column's top and
  // in place of the missing corner chunk, the unknown beyond the region's edge.
  CaptureChunkSnapshot(WorldVal, GetChunkFromWorld(WorldVal, 0, 0, 0), Snap);
  bool Rock = SnapshotSkyLightAt(Snap, PROBE, -1, PROBE) == 0U;
  CaptureChunkSnapshot(WorldVal, GetChunkFromWorld(WorldVal, 0, REGION_LAYERS - 1, 0),
                       Snap);
  bool SkyAbove = SnapshotSkyLightAt(Snap, PROBE, CHUNK_SIZE, PROBE) == SKY_LIGHT_FULL;
  CaptureChunkSnapshot(WorldVal, GetChunkFromWorld(WorldVal, 0, REGION_LAYERS - 1, 1),
                       Snap);
  bool SkyBeside = SnapshotSkyLightAt(Snap, CHUNK_SIZE, PROBE, PROBE) == SKY_LIGHT_FULL;
  CaptureChunkSnapshot(WorldVal, GetChunkFromWorld(WorldVal, REGION_LO, REGION_LAYERS - 1, 0),
                       Snap);
  bool Unknown = SnapshotSkyLightAt(Snap, -1, PROBE, PROBE) == SKY_LIGHT_FULL;
  free(Snap);
  bool Passed = Check(Captured + Empty == REGION_CHUNKS - 1 && Captured > 0 &&
                          Mismatches == 0,
                      "every snapshot cell equals the live reading") &&
                Check(Rock && SkyAbove && SkyBeside && Unknown,
                      "snapshot margins: rock 0, open sky 15, unloaded edge 15");
  if (Passed) {
    LogInfo("LIGHT_TEST: ok %d snapshots match live light over the interior and "
            "all 6 margins (rock 0, sky above and beside 15, edge 15); %d empty "
            "chunks the mesher never captures",
            Captured, Empty);
  }
  return Passed;
}

// --- a client world -------------------------------------------------------------

// The canopy scene encoded chunk by chunk as the server sends it and decoded
// into a fresh world in another order: the client lights it from the chunks
// alone, and must get the server's field exactly.
static bool TestClientWorld(LightTest *T) {
  World *WorldVal = T->WorldVal;
  if (!ResetWorld(WorldVal) ||
      !BuildScene(WorldVal, &T->Blocks, SCENE_CANOPY, ORDER_TOP_DOWN)) {
    return false;
  }
  CaptureRegion(WorldVal, T->First);
  uint8_t *Packets = (uint8_t *)malloc((size_t)REGION_CHUNKS * NET_MAX_PACKET_BYTES);
  int Sizes[REGION_CHUNKS] = {0};
  if (!Check(Packets != (uint8_t *)0, "packet allocation")) {
    return false;
  }
  bool Passed = true;
  for (int Idx = 0; Idx < REGION_CHUNKS && Passed; Idx++) {
    int Cx = 0;
    int Cy = 0;
    int Cz = 0;
    RegionChunk(Idx, &Cx, &Cy, &Cz);
    Sizes[Idx] = NetEncodeChunkData(GetChunkFromWorld(WorldVal, Cx, Cy, Cz),
                                    Packets + ((size_t)Idx * NET_MAX_PACKET_BYTES),
                                    NET_MAX_PACKET_BYTES);
    Passed = Check(Sizes[Idx] > 0, "chunk encoded");
  }
  Passed = Passed && ResetWorld(WorldVal);
  int Order[REGION_CHUNKS];
  MakeOrder(ORDER_SHUFFLED, Order);
  bool Unlit = true;
  for (int Step = 0; Step < REGION_CHUNKS && Passed; Step++) {
    int Idx = Order[Step];
    int Cx = 0;
    int Cy = 0;
    int Cz = 0;
    RegionChunk(Idx, &Cx, &Cy, &Cz);
    Chunk *ChunkVal = WorldInsertChunk(WorldVal, Cx, Cy, Cz);
    Passed = Check(ChunkVal != (Chunk *)0 &&
                       NetDecodeChunkData(ChunkVal,
                                          Packets + ((size_t)Idx * NET_MAX_PACKET_BYTES),
                                          Sizes[Idx]),
                   "chunk decoded into the client world");
    if (Passed) {
      Unlit = Unlit && !ChunkVal->SkyLightReady && ChunkVal->SkyLight == (uint8_t *)0;
      WorldCommitChunk(WorldVal, ChunkVal);
    }
  }
  free(Packets);
  if (!Passed) {
    return false;
  }
  CaptureRegion(WorldVal, T->Second);
  Passed = Check(Unlit, "a decoded chunk carries no light until it is committed") &&
           Check(CountDifferences(T->First, T->Second, "client world") == 0,
                 "the client derives the server's light from the chunks alone");
  if (Passed) {
    Ok("client world from 27 chunk packets (shuffled) derives identical sky light; "
       "the wire format is unchanged");
  }
  return Passed;
}

// --- real terrain ----------------------------------------------------------------

typedef struct {
  uint8_t *Bytes;
  uint8_t *Uniform;
  bool *Lit;
  int Count;
} WorldLight;

static bool CaptureWorld(const World *WorldVal, WorldLight *Out) {
  Out->Count = WorldVal->ChunkCount;
  Out->Bytes = (uint8_t *)malloc((size_t)Out->Count * CHUNK_SKY_LIGHT_BYTES);
  Out->Uniform = (uint8_t *)malloc((size_t)Out->Count);
  Out->Lit = (bool *)malloc((size_t)Out->Count * sizeof(bool));
  if (Out->Bytes == (uint8_t *)0 || Out->Uniform == (uint8_t *)0 ||
      Out->Lit == (bool *)0) {
    return false;
  }
  for (int Idx = 0; Idx < Out->Count; Idx++) {
    const Chunk *ChunkVal = &WorldVal->Chunks[Idx];
    Out->Lit[Idx] = WorldVal->SlotInUse[Idx] && ChunkVal->SkyLightReady;
    uint8_t *Slot = Out->Bytes + ((size_t)Idx * CHUNK_SKY_LIGHT_BYTES);
    if (!Out->Lit[Idx]) {
      continue;
    }
    Out->Uniform[Idx] = ChunkVal->UniformSkyLight;
    if (ChunkVal->SkyLight != (uint8_t *)0) {
      memcpy(Slot, ChunkVal->SkyLight, CHUNK_SKY_LIGHT_BYTES);
    } else {
      uint8_t Pair = (uint8_t)(ChunkVal->UniformSkyLight |
                               (unsigned)(ChunkVal->UniformSkyLight << CHUNK_SKY_LIGHT_BITS));
      memset(Slot, Pair, CHUNK_SKY_LIGHT_BYTES);
    }
  }
  return true;
}

static void FreeWorldLight(WorldLight *Light) {
  free(Light->Bytes);
  free(Light->Uniform);
  free(Light->Lit);
  *Light = (WorldLight){0};
}

static int CompareWorld(const World *WorldVal, const WorldLight *Light) {
  int Differences = 0;
  for (int Idx = 0; Idx < Light->Count; Idx++) {
    const Chunk *ChunkVal = &WorldVal->Chunks[Idx];
    bool Lit = WorldVal->SlotInUse[Idx] && ChunkVal->SkyLightReady;
    if (Lit != Light->Lit[Idx]) {
      Differences++;
      continue;
    }
    if (!Lit) {
      continue;
    }
    const uint8_t *Saved = Light->Bytes + ((size_t)Idx * CHUNK_SKY_LIGHT_BYTES);
    for (unsigned Cell = 0; Cell < (unsigned)CHUNK_VOLUME; Cell++) {
      unsigned Expected = ((unsigned)Saved[Cell >> 1U] >>
                           ((Cell & 1U) * CHUNK_SKY_LIGHT_BITS)) &
                          CHUNK_SKY_LIGHT_MASK;
      if (ChunkGetSkyLightCell(ChunkVal, Cell) != Expected) {
        if (Differences < MAX_REPORTED) {
          LogError("LIGHT_TEST: chunk (%d, %d, %d) cell %u: %u, before %u",
                   ChunkVal->ChunkX, ChunkVal->ChunkY, ChunkVal->ChunkZ, Cell,
                   ChunkGetSkyLightCell(ChunkVal, Cell), Expected);
        }
        Differences++;
        break;
      }
    }
  }
  return Differences;
}

// Incremental light of the loaded world against fresh relights in both slot
// orders; Seconds receives the duration of the first relight.
static bool RelightMatches(World *WorldVal, const char *What, double *Seconds) {
  WorldLight Saved = {0};
  if (!Check(CaptureWorld(WorldVal, &Saved), "light capture allocation")) {
    FreeWorldLight(&Saved);
    return false;
  }
  bool Passed = true;
  for (int Pass = 0; Pass < 2 && Passed; Pass++) {
    double Start = OsGetTimeSeconds();
    SkyLightRelightAll(WorldVal, Pass == 1);
    if (Pass == 0 && Seconds != (double *)0) {
      *Seconds = OsGetTimeSeconds() - Start;
    }
    int Differences = CompareWorld(WorldVal, &Saved);
    if (Differences > 0) {
      LogError("LIGHT_TEST: FAIL %s: %d chunks differ from a relight (%s order)", What,
               Differences, (Pass == 0) ? "forward" : "reverse");
      Passed = false;
    }
  }
  FreeWorldLight(&Saved);
  return Passed;
}

// Rules every lit field obeys: opaque cells hold 0, and a column open to the
// sky from the top of the loaded world down is 15 all the way.
static bool CheckInvariants(World *WorldVal, int *OutBeams) {
  int Violations = 0;
  int Beams = 0;
  for (int Idx = 0; Idx < WorldVal->ChunkCount; Idx++) {
    const Chunk *ChunkVal = &WorldVal->Chunks[Idx];
    if (!WorldVal->SlotInUse[Idx] || !ChunkVal->SkyLightReady) {
      continue;
    }
    for (unsigned Cell = 0; Cell < (unsigned)CHUNK_VOLUME; Cell++) {
      if (SkyLightOpacity(ChunkGetCell(ChunkVal, Cell)) >= SKY_LIGHT_OPACITY_OPAQUE &&
          ChunkGetSkyLightCell(ChunkVal, Cell) != 0U) {
        Violations++;
      }
    }
    if (!WorldIsUnloadedSky(WorldVal, ChunkVal->ChunkX, ChunkVal->ChunkY + 1,
                            ChunkVal->ChunkZ)) {
      continue;
    }
    for (int X = 0; X < CHUNK_SIZE; X++) {
      for (int Z = 0; Z < CHUNK_SIZE; Z++) {
        for (int Y = CHUNK_SIZE - 1; Y >= 0; Y--) {
          if (SkyLightOpacity(ChunkGetLocal(ChunkVal, X, Y, Z)) != SKY_LIGHT_OPACITY_CLEAR) {
            break;
          }
          Beams++;
          Violations += (ChunkGetSkyLight(ChunkVal, X, Y, Z) != SKY_LIGHT_FULL) ? 1 : 0;
        }
      }
    }
  }
  *OutBeams = Beams;
  return Violations == 0;
}

static void LogWorldStats(const World *WorldVal, const char *Label) {
  SkyLightStats Stats;
  SkyLightGetStats(WorldVal, &Stats);
  double Uniform = (Stats.ReadyChunks > 0)
                       ? PERCENT * (double)(Stats.ReadyChunks - Stats.ArrayChunks) /
                             (double)Stats.ReadyChunks
                       : 0.0;
  double PerChunk = (Stats.ChunksLit > 0U)
                        ? SECONDS_TO_MICROS * Stats.SecondsLit / (double)Stats.ChunksLit
                        : 0.0;
  LogInfo("LIGHT_TEST: %s: %d lit of %d generated chunks, %.1f%% uniform (%d arrays, "
          "%.2f MB); %llu chunks lit in %.1f ms (%.1f us each), %llu edits %.2f ms, "
          "%llu evictions %.2f ms, creations %.2f ms",
          Label, Stats.ReadyChunks, Stats.GeneratedChunks, Uniform, Stats.ArrayChunks,
          (double)Stats.HeapBytes / BYTES_PER_MB, (unsigned long long)Stats.ChunksLit,
          Stats.SecondsLit * MILLIS_PER_SECOND, PerChunk,
          (unsigned long long)Stats.BlockChanges, Stats.SecondsEdits * MILLIS_PER_SECOND,
          (unsigned long long)Stats.Evictions, Stats.SecondsEvictions * MILLIS_PER_SECOND,
          Stats.SecondsCreations * MILLIS_PER_SECOND);
}

static bool SettleAt(ServerState *Server, Vec3 Position) {
  Server->PlayerVal.Position = Position;
  return Check(ServerWaitForWorldSettle(Server, SETTLE_TIMEOUT_SECONDS),
               "server world settles after the move");
}

static bool TestRealTerrain(ServerState *Server, const LightBlocks *B) {
  World *WorldVal = Server->WorldVal;
  LogWorldStats(WorldVal, "spawn terrain");
  int Beams = 0;
  double RelightSeconds = 0.0;
  SkyLightStats Stats;
  SkyLightGetStats(WorldVal, &Stats);
  bool Passed =
      Check(Stats.ReadyChunks == Stats.GeneratedChunks && !Stats.Failed,
            "every generated chunk of the spawn area is lit") &&
      Check(CheckInvariants(WorldVal, &Beams), "opaque cells dark, open columns 15") &&
      Check(RelightMatches(WorldVal, "spawn terrain", &RelightSeconds),
            "spawn terrain equals a relight in both slot orders");
  if (!Passed) {
    return false;
  }
  LogInfo("LIGHT_TEST: ok spawn terrain: %d chunks equal a relight forward and "
          "reverse (%.1f ms, %.1f us/chunk), %d open-sky cells 15",
          Stats.ReadyChunks, RelightSeconds * MILLIS_PER_SECOND,
          SECONDS_TO_MICROS * RelightSeconds / (double)((Stats.ReadyChunks > 0) ? Stats.ReadyChunks : 1),
          Beams);

  // A shaft dug at the spawn and a roof built above it.
  Vec3 Feet = Server->PlayerVal.Position;
  int Px = (int)Feet.x;
  int Py = (int)Feet.y;
  int Pz = (int)Feet.z;
  for (int Depth = 1; Depth <= REAL_SHAFT_DEPTH; Depth++) {
    SetBlock(WorldVal, Px, Py - Depth, Pz, BLOCK_ID_AIR);
  }
  for (int Dx = -REAL_ROOF_HALF; Dx <= REAL_ROOF_HALF; Dx++) {
    for (int Dz = -REAL_ROOF_HALF; Dz <= REAL_ROOF_HALF; Dz++) {
      SetBlock(WorldVal, Px + Dx, Py + REAL_ROOF_LIFT, Pz + Dz, B->Stone);
    }
  }
  Passed = Check(RelightMatches(WorldVal, "edited spawn", (double *)0),
                 "edited spawn terrain equals a relight");
  if (!Passed) {
    return false;
  }

  // Moving away and back evicts, creates and generates thousands of chunks.
  Vec3 Away = {Feet.x + (float)REAL_MOVE_BLOCKS, Feet.y, Feet.z};
  Passed = SettleAt(Server, Away) &&
           Check(RelightMatches(WorldVal, "after moving away", (double *)0),
                 "after moving away the light equals a relight") &&
           SettleAt(Server, Feet) &&
           Check(RelightMatches(WorldVal, "after moving back", (double *)0),
                 "after moving back the light equals a relight") &&
           Check(CheckInvariants(WorldVal, &Beams), "invariants after the moves");
  if (Passed) {
    LogWorldStats(WorldVal, "after the moves");
    Ok("real terrain: edits, a 160-block move and the return equal fresh relights");
  }
  return Passed;
}

bool RunLightSelfTest(ServerState *Server) {
  LightTest T = {
      .WorldVal = (World *)malloc(sizeof(World)),
      .Grid = (ReferenceGrid *)malloc(sizeof(ReferenceGrid)),
      .First = (uint8_t *)malloc((size_t)GRID_XZ * REGION_Y * GRID_XZ),
      .Second = (uint8_t *)malloc((size_t)GRID_XZ * REGION_Y * GRID_XZ),
      .Third = (uint8_t *)malloc((size_t)GRID_XZ * REGION_Y * GRID_XZ),
  };
  bool Passed = Check(T.WorldVal != (World *)0 && T.Grid != (ReferenceGrid *)0 &&
                          T.First != (uint8_t *)0 && T.Second != (uint8_t *)0 &&
                          T.Third != (uint8_t *)0,
                      "test allocation") &&
                ResolveBlocks(&T.Blocks);
  if (Passed) {
    InitWorld(T.WorldVal);
    Passed = TestOpenSky(&T) && TestRoofs(&T) && TestCanopy(&T) && TestWater(&T) &&
             TestEdits(&T) && TestEvictions(&T) && TestSnapshots(&T) &&
             TestClientWorld(&T);
    DestroyWorld(T.WorldVal);
  }
  free(T.WorldVal);
  free(T.Grid);
  free(T.First);
  free(T.Second);
  free(T.Third);
  return Passed && TestRealTerrain(Server, &T.Blocks);
}
