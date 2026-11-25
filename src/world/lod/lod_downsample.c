#include "world/lod/lod_downsample.h"

#include "world/block_system.h"

_Static_assert(CHUNK_SIZE == LOD_SECTION_SIZE,
               "a chunk downsamples through the section path");

enum {
  GROUP_MEMBERS = 8,
  // Exposure score: a face toward a lower tier above the voxel weighs twice a
  // voxel's exposed side or bottom faces, so a surface layer seen from the sky
  // outvotes the rock beside it.
  EXPOSED_ABOVE_SCORE = 2,
  EXPOSED_SIDE_SCORE = 1
};

// Visibility tiers the 2x2x2 rule ranks by: a group with any voxel of a higher
// tier is represented by a voxel of that tier. Every solid cube (opaque or see
// through) shares the top tier, so the leaves of a canopy compete with the log
// inside it on how much of the group's surface they show, and sea ice stays
// over the water under it.
typedef enum { TIER_AIR = 0, TIER_WATER, TIER_SOLID } LodTier;

typedef struct {
  uint8_t ById[BLOCK_REGISTRY_SIZE];
  uint8_t TierById[BLOCK_REGISTRY_SIZE];
  uint8_t Unregistered;
  uint8_t UnregisteredTier;
} LodClassTable;

static LodClassTable *GetClassTable(void) {
  static LodClassTable Table;
  return &Table;
}

static uint8_t TierOfClass(LodClass Class) {
  switch (Class) {
  case LOD_CLASS_OPAQUE:
  case LOD_CLASS_LEAVES:
    return (uint8_t)TIER_SOLID;
  case LOD_CLASS_WATER:
    return (uint8_t)TIER_WATER;
  case LOD_CLASS_AIR:
  case LOD_CLASS_COUNT:
  default:
    return (uint8_t)TIER_AIR;
  }
}

static uint8_t TierOfBlock(BlockID Id) {
  const LodClassTable *Table = GetClassTable();
  if (Id < BLOCK_REGISTRY_SIZE) {
    return Table->TierById[Id];
  }
  return Table->UnregisteredTier;
}

static LodClass ClassifyDef(const BlockType *Def) {
  if (Def->RenderType == BLOCK_RENDER_CROSS) {
    return LOD_CLASS_AIR;
  }
  if (!Def->IsTransparent) {
    return LOD_CLASS_OPAQUE;
  }
  return Def->IsSolid ? LOD_CLASS_LEAVES : LOD_CLASS_WATER;
}

void LodDownsampleInit(void) {
  LodClassTable *Table = GetClassTable();
  for (int Id = 0; Id < BLOCK_REGISTRY_SIZE; Id++) {
    Table->ById[Id] = (uint8_t)ClassifyDef(GetBlockDef(Id));
  }
  // Air is decided by id, never by its definition.
  Table->ById[BLOCK_ID_AIR] = (uint8_t)LOD_CLASS_AIR;
  Table->Unregistered = (uint8_t)ClassifyDef(GetBlockDef(BLOCK_REGISTRY_SIZE));
  for (int Id = 0; Id < BLOCK_REGISTRY_SIZE; Id++) {
    Table->TierById[Id] = TierOfClass((LodClass)Table->ById[Id]);
  }
  Table->UnregisteredTier = TierOfClass((LodClass)Table->Unregistered);
}

LodClass LodClassifyBlock(BlockID Id) {
  const LodClassTable *Table = GetClassTable();
  if (Id < BLOCK_REGISTRY_SIZE) {
    return (LodClass)Table->ById[Id];
  }
  return (LodClass)Table->Unregistered;
}

LodVoxel LodCanonicalVoxel(BlockID Id, unsigned Biome) {
  if (LodClassifyBlock(Id) == LOD_CLASS_AIR) {
    return LOD_VOXEL_AIR;
  }
  return LodVoxelMake(Id, Biome);
}

// One distinct value among a group's top-tier members, with the votes of
// every member holding it.
typedef struct {
  LodVoxel Voxel;
  int Exposure;
  int Frequency;
  int MaxY;
} GroupCandidate;

static int TierAt(const uint8_t *Tiers, int X, int Y, int Z) {
  return Tiers[LodVoxelIndex(X, Y, Z)];
}

// Faces of the voxel that touch a lower tier inside the input grid; faces on
// the grid's border count as unknown, never as exposed. A log inside leaves
// touches its own tier and scores 0; the leaves around it, touching air, score.
static int ExposureScore(const uint8_t *Tiers, int X, int Y, int Z, int Tier) {
  int Score = 0;
  if (Y + 1 < LOD_SECTION_SIZE && TierAt(Tiers, X, Y + 1, Z) < Tier) {
    Score += EXPOSED_ABOVE_SCORE;
  }
  bool Side = (Y > 0 && TierAt(Tiers, X, Y - 1, Z) < Tier) ||
              (X > 0 && TierAt(Tiers, X - 1, Y, Z) < Tier) ||
              (X + 1 < LOD_SECTION_SIZE && TierAt(Tiers, X + 1, Y, Z) < Tier) ||
              (Z > 0 && TierAt(Tiers, X, Y, Z - 1) < Tier) ||
              (Z + 1 < LOD_SECTION_SIZE && TierAt(Tiers, X, Y, Z + 1) < Tier);
  if (Side) {
    Score += EXPOSED_SIDE_SCORE;
  }
  return Score;
}

// Strict order over the distinct values: summed exposure, then how many
// members hold the value, then the highest of them, then lowest block id, then
// lowest biome. Summing lets the surface a value shows decide, so one log among
// leaves or under a grass floor cannot outrank them by a single exposed face.
static bool CandidateBeats(const GroupCandidate *A, const GroupCandidate *B) {
  if (A->Exposure != B->Exposure) {
    return A->Exposure > B->Exposure;
  }
  if (A->Frequency != B->Frequency) {
    return A->Frequency > B->Frequency;
  }
  if (A->MaxY != B->MaxY) {
    return A->MaxY > B->MaxY;
  }
  BlockID IdA = LodVoxelBlock(A->Voxel);
  BlockID IdB = LodVoxelBlock(B->Voxel);
  if (IdA != IdB) {
    return IdA < IdB;
  }
  return LodVoxelBiome(A->Voxel) < LodVoxelBiome(B->Voxel);
}

static LodVoxel ReduceGroup(const LodVoxel *In, const uint8_t *Tiers, int BaseX,
                            int BaseY, int BaseZ) {
  int Members[GROUP_MEMBERS];
  int Best = TIER_AIR;
  for (int M = 0; M < GROUP_MEMBERS; M++) {
    int X = BaseX + (M & 1);
    int Y = BaseY + ((M >> 1) & 1);
    int Z = BaseZ + ((M >> 2) & 1);
    Members[M] = LodVoxelIndex(X, Y, Z);
    if (Tiers[Members[M]] > Best) {
      Best = Tiers[Members[M]];
    }
  }
  if (Best == TIER_AIR) {
    return LOD_VOXEL_AIR;
  }

  // The winner is one of the best-tier members, so when they all hold one
  // value (solid rock, open water: most groups) the vote cannot change it.
  LodVoxel Single = 0;
  bool HaveSingle = false;
  bool Mixed = false;
  for (int M = 0; M < GROUP_MEMBERS && !Mixed; M++) {
    if (Tiers[Members[M]] != Best) {
      continue;
    }
    if (!HaveSingle) {
      Single = In[Members[M]];
      HaveSingle = true;
    } else if (In[Members[M]] != Single) {
      Mixed = true;
    }
  }
  if (!Mixed) {
    return Single;
  }

  GroupCandidate Candidates[GROUP_MEMBERS];
  int Count = 0;
  for (int M = 0; M < GROUP_MEMBERS; M++) {
    if (Tiers[Members[M]] != Best) {
      continue;
    }
    int X = BaseX + (M & 1);
    int Y = BaseY + ((M >> 1) & 1);
    int Z = BaseZ + ((M >> 2) & 1);
    LodVoxel Value = In[Members[M]];
    int Slot = 0;
    while (Slot < Count && Candidates[Slot].Voxel != Value) {
      Slot++;
    }
    if (Slot == Count) {
      Candidates[Slot] =
          (GroupCandidate){.Voxel = Value, .Exposure = 0, .Frequency = 0, .MaxY = Y};
      Count++;
    }
    GroupCandidate *Candidate = &Candidates[Slot];
    Candidate->Exposure += ExposureScore(Tiers, X, Y, Z, Best);
    Candidate->Frequency++;
    Candidate->MaxY = (Y > Candidate->MaxY) ? Y : Candidate->MaxY;
  }
  int Winner = 0;
  for (int Slot = 1; Slot < Count; Slot++) {
    if (CandidateBeats(&Candidates[Slot], &Candidates[Winner])) {
      Winner = Slot;
    }
  }
  return Candidates[Winner].Voxel;
}

void LodDownsampleVoxels(const LodVoxel In[LOD_SECTION_VOLUME], LodPatch8 *Out) {
  uint8_t Tiers[LOD_SECTION_VOLUME];
  for (int Idx = 0; Idx < LOD_SECTION_VOLUME; Idx++) {
    Tiers[Idx] = TierOfBlock(LodVoxelBlock(In[Idx]));
  }
  for (int X = 0; X < LOD_PATCH_SIZE; X++) {
    for (int Y = 0; Y < LOD_PATCH_SIZE; Y++) {
      for (int Z = 0; Z < LOD_PATCH_SIZE; Z++) {
        Out->Voxels[LodPatchIndex(X, Y, Z)] =
            ReduceGroup(In, Tiers, X * 2, Y * 2, Z * 2);
      }
    }
  }
}

// The rule run on raw block ids instead of voxels. Every 2x2x2 group lies in
// one 4^3 biome cell, so the members that can win share a biome and comparing
// ids ranks them exactly as comparing their voxels would; an id is below 2^16,
// so it never equals LOD_VOXEL_AIR, the value an all-air group returns. The
// voxel is packed once per group, with the cell's biome.
void LodDownsampleSnapshot(const ChunkSnapshot *Snap, LodPatch8 *Out) {
  _Static_assert(BIOME_CELL_SIZE == 2 * 2, "a 2x2x2 group must fit a biome cell");
  LodVoxel Ids[LOD_SECTION_VOLUME];
  uint8_t Tiers[LOD_SECTION_VOLUME];
  for (int X = 0; X < CHUNK_SIZE; X++) {
    for (int Y = 0; Y < CHUNK_SIZE; Y++) {
      for (int Z = 0; Z < CHUNK_SIZE; Z++) {
        BlockID Id = Snap->Blocks[X + 1][Y + 1][Z + 1];
        int Idx = LodVoxelIndex(X, Y, Z);
        Ids[Idx] = Id;
        Tiers[Idx] = TierOfBlock(Id);
      }
    }
  }
  for (int X = 0; X < LOD_PATCH_SIZE; X++) {
    for (int Y = 0; Y < LOD_PATCH_SIZE; Y++) {
      for (int Z = 0; Z < LOD_PATCH_SIZE; Z++) {
        LodVoxel Winner = ReduceGroup(Ids, Tiers, X * 2, Y * 2, Z * 2);
        LodVoxel Value = LOD_VOXEL_AIR;
        if (Winner != LOD_VOXEL_AIR) {
          // The chunk's own biome cells sit one in from the snapshot origin
          // on X and Z, exactly where SnapshotLocalBiome reads them.
          unsigned Biome = Snap->BiomeCells[(X / 2) + 1][Y / 2][(Z / 2) + 1];
          Value = LodVoxelMake((BlockID)Winner, Biome);
        }
        Out->Voxels[LodPatchIndex(X, Y, Z)] = Value;
      }
    }
  }
}

void LodPatchFill(LodPatch8 *Out, LodVoxel Value) {
  for (int Idx = 0; Idx < LOD_PATCH_VOLUME; Idx++) {
    Out->Voxels[Idx] = Value;
  }
}

// Every 2x2x2 group lies inside one biome cell and holds one value, so the
// rule returns that value: the cell's canonical voxel.
void LodDownsampleUniformChunk(
    BlockID Id,
    const unsigned char BiomeMap[BIOME_CELLS_PER_CHUNK][BIOME_CELLS_PER_CHUNK]
                                [BIOME_CELLS_PER_CHUNK],
    LodPatch8 *Out) {
  if (LodClassifyBlock(Id) == LOD_CLASS_AIR) {
    LodPatchFill(Out, LOD_VOXEL_AIR);
    return;
  }
  enum { PATCH_PER_BIOME_CELL = LOD_PATCH_SIZE / BIOME_CELLS_PER_CHUNK };
  for (int X = 0; X < LOD_PATCH_SIZE; X++) {
    for (int Y = 0; Y < LOD_PATCH_SIZE; Y++) {
      for (int Z = 0; Z < LOD_PATCH_SIZE; Z++) {
        unsigned Biome = BiomeMap[X / PATCH_PER_BIOME_CELL]
                                 [Y / PATCH_PER_BIOME_CELL]
                                 [Z / PATCH_PER_BIOME_CELL];
        Out->Voxels[LodPatchIndex(X, Y, Z)] = LodVoxelMake(Id, Biome);
      }
    }
  }
}

void LodDownsampleSection(const LodSection *Section, LodPatch8 *Out) {
  LodVoxel In[LOD_SECTION_VOLUME];
  LodSectionDecode(Section, In);
  LodDownsampleVoxels(In, Out);
}
