#ifndef WORLD_RIVERS_H
#define WORLD_RIVERS_H

#include <stdbool.h>
#include <stdint.h>

// Rivers (worldgen v2): a drainage network on a coarse grid of cells, carved
// into the terrain shape and holding water above the sea.
//
// - Nodes: one per cell (cellSize blocks), at the lowest pre-river terrain
//   among the jittered lattice positions nearest a relief valley line (lowest
//   |relief macro|). Each node keeps that height (the shape after relief and
//   erosion, before any carve) and its coast distance S.
// - Flow: every land node drains to the 8-neighbour with the lowest potential
//   P = height + lambda * S, when one is lower. A node with none is a sink; a
//   minimax flood over the cells within sinkReach of it finds the lowest pass
//   to a node lower than the sink, and the path there overrides the flow of
//   the nodes on it. Sinks with no lower node in reach stay endorheic.
// - Order: flow accumulation counts the nodes upstream, capped; a node starts
//   a river once it reaches the source threshold, and width and depth grow
//   with it (estuaries widen near the coast).
// - Level: W(node) = max(W(downstream), floor(floor - drop)), the sea level
//   at the ocean, so the water never rises downstream; along a link it steps
//   down in evenly spaced whole-block steps (cascades).
// - Route: each link is halved a few times, every new point moved to the
//   lowest terrain across its span, and smoothed into a curve; the channel
//   meanders about that curve, wider and slower for larger rivers.
//
// Every value is a pure function of (cell, seed), whatever order or thread
// asks first; nodes and sinks are memoised in tables shared by all threads.
// The shape (terrain_shape.c) carves the channel and its valley sides, raises
// banks and sills that hold a higher level nearby (RiverWaterNear), and takes
// the channel's level as the column's water. Parameters live in
// assets/worldgen/rivers.json, the meander fields in noise.json.

enum {
  // Water of a lattice column outside every channel.
  RIVER_NO_WATER = -32768,
  // Lattice columns around a column (each way) whose water its banks hold.
  RIVER_BANK_LATTICE_REACH = 2,
  RIVER_COLUMN_CHANNELS = 2,
  // Upper bound on a link curve's points (RiverLinkCurve).
  RIVER_MAX_CURVE_POINTS = 40
};

// Lake ids of placed ponds carry this bit; sink lakes' do not.
#define RIVER_POND_ID_BIT UINT32_C(0x80000000)

typedef enum {
  RIVER_BED_NONE = 0,
  RIVER_BED_SAND,
  RIVER_BED_GRAVEL,
  RIVER_BED_CLAY,
  RIVER_BED_COUNT
} RiverBed;

typedef struct {
  // Distance to the channel edge in blocks, negative inside the channel.
  float Edge;
  float HalfWidth;
  float Depth;
  int Water;
} RiverChannel;

typedef struct {
  // The level the channels holding this lattice column impose (the highest
  // of them), RIVER_NO_WATER outside every channel.
  int Water;
  // Smallest Edge over the nearby channels; very large with none near.
  float Edge;
  // The nearest channels (by Edge) whose valley may reach the column.
  int Count;
  RiverChannel Channels[RIVER_COLUMN_CHANNELS];
  RiverBed Bed;
  // Whether the column lies in a lake (a sink lake's basin or a placed pond),
  // which one, and the signed distance to the nearest lake boundary (negative
  // inside, very large with no lake near).
  bool Lake;
  uint32_t LakeId;
  float LakeEdge;
} RiverColumn;

void InitRivers(void);

// Meander fields from noise.json; missing entries keep defaults.
void LoadRiverNoise(const char *FilePath);

// Parameters from rivers.json; a missing or rejected file leaves the world
// without rivers, with the reason logged.
void LoadRivers(const char *FilePath);

bool RiversLoaded(void);

// The river at a lattice column whose coast distance is Coast.
RiverColumn SampleRiverColumn(int LatticeX, int LatticeZ, uint64_t Seed,
                              float Coast);

// The placed pond of pond grid cell (GridX, GridZ), when it has one: its
// centre and radius in blocks.
bool RiverPondAt(int GridX, int GridZ, uint64_t Seed, int *OutX, int *OutZ,
                 float *OutRadius);

// Whether a lattice column lies in a lake (as SampleRiverColumn), and its
// level and id, without the channels: cheap for maps.
bool RiverLakeAt(int LatticeX, int LatticeZ, uint64_t Seed, int *OutLevel,
                 uint32_t *OutId);

// The same, reading the coast distance only when the column is not memoised.
RiverColumn SampleRiverColumnAt(int LatticeX, int LatticeZ, uint64_t Seed);

// The column's base after the river carve: the channel bed inside a channel,
// valley sides rising from the bank beyond it, Base where neither is lower.
// OutCapped is set when a valley side had to steepen to stay within the
// configured reach (canyon cap).
float RiverCarveBase(const RiverColumn *River, float Base, bool *OutCapped);

// Whether the column lies close enough to a channel for its banks to matter.
bool RiverColumnNearChannel(const RiverColumn *River);

// The highest channel level within RIVER_BANK_LATTICE_REACH lattice columns of
// (LatticeX, LatticeZ), RIVER_NO_WATER when none: a lattice column holding less
// water must stand above it so neither the channel nor a cascade leaks.
int RiverWaterNear(int LatticeX, int LatticeZ, uint64_t Seed);

// Blocks a dry bank stands above the water it holds, and how far a cascade's
// sill (a channel column under a higher level nearby) stands above that level.
float RiverBankMargin(void);
float RiverSillMargin(void);

// Scale on the 3D noise variation near a channel: 0 in the corridor, 1 away.
float RiverVariationScale(const RiverColumn *River);

// ---- Network inspection (atlas, self-test) --------------------------------

typedef struct {
  int CellX;
  int CellZ;
  // Node position (a lattice column) and its pre-river values.
  int X;
  int Z;
  float Base;
  float Coast;
  float Potential;
  bool Ocean;
  // Flow set by a sink's path rather than steepest descent, and whether that
  // sink fills to a lake (no gorge).
  bool Routed;
  bool RouteLake;
  // The sink lake holding the node (RIVER_NO_WATER when none) and its sink.
  int LakeLevel;
  int LakeCellX;
  int LakeCellZ;
  // Downstream node, when HasDown, the middle point of the link's route and
  // the share of its curve's length before the coast (1 unless it runs into
  // the sea).
  bool HasDown;
  int DownCellX;
  int DownCellZ;
  int ViaX;
  int ViaZ;
  float Shore;
  // True when the flow from here reaches the ocean (false: endorheic).
  bool Drains;
  int Accumulation;
  int Water;
} RiverNodeInfo;

RiverNodeInfo RiverNodeAt(int CellX, int CellZ, uint64_t Seed);

typedef enum {
  RIVER_SINK_NOT = 0,
  // A sink with no lower node within its reach.
  RIVER_SINK_ENDORHEIC,
  // Resolved, but its pour point lies too low (or not above it) for a lake.
  RIVER_SINK_DRY,
  RIVER_SINK_LAKE,
  // Resolved, but its basin is too large or deep: its path cuts a gorge.
  RIVER_SINK_OVERSIZED
} RiverSinkState;

// What the node at (CellX, CellZ) is as a sink, and its basin's node count.
RiverSinkState RiverSinkAt(int CellX, int CellZ, uint64_t Seed,
                           int *OutBasinNodes);

int RiverCellSize(void);
int RiverSourceAccumulation(void);
int RiverAccumulationCap(void);
float RiverLambda(void);
float RiverDrop(void);

// The curve of the link from node (CellX, CellZ) to its downstream node, in
// blocks; returns its point count (0 without a link). Max must be at least
// RIVER_MAX_CURVE_POINTS.
int RiverLinkCurve(int CellX, int CellZ, uint64_t Seed, double *OutX,
                   double *OutZ, int Max);

// Channel width in blocks for an accumulation at coast distance Coast.
float RiverWidth(int Accumulation, float Coast);

// The level along the link from A (level WaterA) to its downstream B (level
// WaterB) at the share Along of its path Length: whole-block steps at most
// every stepSpacing blocks, the whole fall done by the share Shore (the coast,
// on a link into the sea; 1 otherwise).
int RiverLinkWater(int WaterA, int WaterB, float Length, float Along,
                   float Shore);

// Diagnostics: the shared tables are emptied (self-test only, while no other
// thread generates), and counters of node evaluations and canyon caps.
void RiverResetCaches(void);
uint64_t RiverNodeEvaluations(void);
void RiverCountCarve(bool InValley, bool Capped);
void RiverCarveCounts(uint64_t *OutValley, uint64_t *OutCapped);
void RiverResetCarveCounts(void);

#endif
