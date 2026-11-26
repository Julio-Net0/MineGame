#ifndef WORLD_SKY_LIGHT_H
#define WORLD_SKY_LIGHT_H

#include "world/block_id.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Sky light: 0..15 per cell, derived from the blocks of the loaded chunks and
// never saved or sent (a client computes it from the chunks it holds, exactly
// as the world that generated them does). Renderer-free; main thread only.
//
// Rules, per cell (opacity from the block registry, SkyLightOpacity):
//   - light entering a cell costs max(1, opacity) and opaque cells hold 0,
//   - except straight down: a full 15 passes into a cell of opacity 0 intact,
//     so open sky reaches the ground at 15 however far below it lies,
//   - sources are only the sky: above a column's highest loaded chunk (or the
//     generation ceiling) every absent cell is open air at 15.
// The light of a world is the unique field these rules give for its loaded
// chunks, whatever order they arrived, were edited or left in.
//
// A chunk is lit once it is generated and the chunk above it is lit or
// absent, so light settles top down. The mesher waits for it (see
// AreNeighborsGenerated), and every change marks the chunks whose snapshot
// reads a changed cell dirty.

typedef struct World World;
struct Chunk;

enum {
  SKY_LIGHT_FULL = 15,
  SKY_LIGHT_OPACITY_CLEAR = 0,
  // Leaves, glass, ice: break the vertical beam, dim by one per block.
  SKY_LIGHT_OPACITY_SEE_THROUGH = 1,
  // Water: dims a full beam by two per block.
  SKY_LIGHT_OPACITY_FLUID = 2,
  SKY_LIGHT_OPACITY_OPAQUE = 15
};

// Builds the opacity table from the block registry: air and cross plants 0,
// see-through solid cubes 1, see-through fluids 2, everything else 15. Call
// after LoadAllBlockDefinitions and before any world is lit.
void SkyLightInit(void);

unsigned SkyLightOpacity(BlockID Id);

// Light a cell of opacity Opacity receives from a neighbour holding Light;
// FromAbove when the neighbour lies directly above it.
static inline unsigned SkyLightContribution(unsigned Light, unsigned Opacity,
                                            bool FromAbove) {
  if (Opacity >= SKY_LIGHT_OPACITY_OPAQUE) {
    return 0;
  }
  if (FromAbove && Light == SKY_LIGHT_FULL &&
      Opacity == SKY_LIGHT_OPACITY_CLEAR) {
    return SKY_LIGHT_FULL;
  }
  unsigned Cost = (Opacity > 1U) ? Opacity : 1U;
  return (Light > Cost) ? Light - Cost : 0U;
}

// Per-world engine state (queues and caches). NULL when it cannot be
// allocated; every hook then lights chunks with the uniform default instead.
typedef struct SkyLightEngine SkyLightEngine;
SkyLightEngine *SkyLightCreate(void);
void SkyLightDestroy(SkyLightEngine *Engine);

// --- world hooks (called by world.c) ----------------------------------------

// A generated chunk reached the main thread. Lights it when the chunk above is
// lit or absent, then every generated chunk below waiting on it.
void SkyLightOnChunkGenerated(World *WorldVal, struct Chunk *ChunkVal);

// A position entered the map. HadColumn and OldTop describe its column just
// before (WorldGetLoadedColumnTop): positions whose sky/rock reading the new
// top changes are relit beside them. Between SkyLightBeginCreations and
// SkyLightEndCreations this waits for the end, so a pass that creates many
// chunks settles each column once against its final top.
void SkyLightOnChunkCreated(World *WorldVal, const struct Chunk *ChunkVal,
                            bool HadColumn, int OldTop);
void SkyLightBeginCreations(World *WorldVal);
void SkyLightEndCreations(World *WorldVal);

// A chunk is about to leave the map: records its light, which its lit
// neighbours may have taken. Must be followed by SkyLightOnChunkRemoved once
// it is gone.
void SkyLightOnChunkEvicting(World *WorldVal, struct Chunk *ChunkVal);
// The recorded positions are absent now: their lit neighbours read them as
// sky or rock, and a chunk below waiting on one is lit. Between
// SkyLightBeginEvictions and SkyLightEndEvictions this waits for the end, so
// a pass that evicts many chunks only relights the neighbours that stay.
void SkyLightOnChunkRemoved(World *WorldVal);
void SkyLightBeginEvictions(World *WorldVal);
void SkyLightEndEvictions(World *WorldVal);

// A block of a lit chunk changed from OldId to NewId (SetBlockInWorld).
void SkyLightOnBlockChange(World *WorldVal, struct Chunk *ChunkVal, int LocalX,
                           int LocalY, int LocalZ, BlockID OldId,
                           BlockID NewId);

// --- tests and diagnostics ---------------------------------------------------

// Forgets every chunk's light and lights the generated chunks again from
// scratch, in slot order (Reverse: last slot first). The result must equal
// the incremental one exactly.
void SkyLightRelightAll(World *WorldVal, bool Reverse);

typedef struct {
  // Generated chunks, those lit, and the lit ones holding an array.
  int GeneratedChunks;
  int ReadyChunks;
  int ArrayChunks;
  size_t HeapBytes;
  // Cumulative work since the world was created.
  uint64_t ChunksLit;
  uint64_t BlockChanges;
  uint64_t Evictions;
  uint64_t CellsRaised;
  uint64_t CellsCleared;
  double SecondsLit;
  double SecondsEdits;
  double SecondsEvictions;
  double SecondsCreations;
  bool Failed;
} SkyLightStats;

void SkyLightGetStats(const World *WorldVal, SkyLightStats *Out);

// The light the mesher's snapshot reads at a block: a lit chunk's cell, 0 in
// unloaded rock, 15 anywhere else (open sky, unknown, a chunk not lit yet).
unsigned GetSkyLightFromWorld(World *WorldVal, int BlockX, int BlockY,
                              int BlockZ);

#endif
