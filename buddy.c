#include "buddy.h"
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#define NULL ((void *)0)

#define PAGE_SIZE 4096
#define MAX_RANK 16

typedef struct FreeRankList {
    int numBlocks;     /* Total blocks at this rank */
    int *stack;        /* LIFO stack of free block indices */
    int count;         /* Current number of free blocks */
    char *inFree;      /* Membership map: 1 if block index is free */
    int *position;     /* Position of block index in stack, -1 if not present */
} FreeRankList;

static char *basePtr = NULL;
static int totalPages = 0;
static int gMaxRank = 0; /* Actual max rank for current pool */

/* Allocation metadata: rank stored at the starting page index of an allocated block. 0 means free/not a start. */
static int *allocatedRankAtStart = NULL; /* length totalPages */

static FreeRankList freeLists[MAX_RANK + 1]; /* 1..MAX_RANK used */

static inline int pages_per_rank(int rank) { return 1 << (rank - 1); }

static inline void freelist_reset(FreeRankList *fr) {
    fr->numBlocks = 0;
    fr->stack = NULL;
    fr->count = 0;
    fr->inFree = NULL;
    fr->position = NULL;
}

static void release_all_structures(void) {
    for (int r = 1; r <= MAX_RANK; ++r) {
        if (freeLists[r].stack) free(freeLists[r].stack);
        if (freeLists[r].inFree) free(freeLists[r].inFree);
        if (freeLists[r].position) free(freeLists[r].position);
        freelist_reset(&freeLists[r]);
    }
    if (allocatedRankAtStart) {
        free(allocatedRankAtStart);
        allocatedRankAtStart = NULL;
    }
    basePtr = NULL;
    totalPages = 0;
    gMaxRank = 0;
}

static inline void push_block(int rank, int blockIndex) {
    FreeRankList *fr = &freeLists[rank];
    /* Guard: should not push beyond capacity */
    if (blockIndex < 0 || blockIndex >= fr->numBlocks) return;
    if (fr->inFree[blockIndex]) return; /* already present */
    fr->position[blockIndex] = fr->count;
    fr->stack[fr->count] = blockIndex;
    fr->count += 1;
    fr->inFree[blockIndex] = 1;
}

static inline int pop_block(int rank) {
    FreeRankList *fr = &freeLists[rank];
    if (fr->count <= 0) return -1;
    int blockIndex = fr->stack[fr->count - 1];
    fr->count -= 1;
    fr->inFree[blockIndex] = 0;
    fr->position[blockIndex] = -1;
    return blockIndex;
}

static inline void remove_block(int rank, int blockIndex) {
    FreeRankList *fr = &freeLists[rank];
    if (blockIndex < 0 || blockIndex >= fr->numBlocks) return;
    if (!fr->inFree[blockIndex]) return;
    int pos = fr->position[blockIndex];
    int lastIdx = fr->stack[fr->count - 1];
    /* Swap with last */
    fr->stack[pos] = lastIdx;
    fr->position[lastIdx] = pos;
    fr->count -= 1;
    fr->inFree[blockIndex] = 0;
    fr->position[blockIndex] = -1;
}

int init_page(void *p, int pgcount) {
    /* Basic validation */
    if (p == NULL || pgcount <= 0) return -EINVAL;

    /* Reset any previous state */
    release_all_structures();

    basePtr = (char *)p;
    totalPages = pgcount;

    /* Determine maximum usable rank (capped at MAX_RANK) */
    gMaxRank = 1;
    while (gMaxRank < MAX_RANK && (1 << (gMaxRank - 1)) < totalPages) {
        gMaxRank++;
    }

    /* Initialize free lists for ranks 1..gMaxRank */
    for (int r = 1; r <= MAX_RANK; ++r) {
        freelist_reset(&freeLists[r]);
    }
    for (int r = 1; r <= gMaxRank; ++r) {
        int numBlocks = totalPages / pages_per_rank(r);
        freeLists[r].numBlocks = numBlocks;
        if (numBlocks > 0) {
            freeLists[r].stack = (int *)malloc(sizeof(int) * numBlocks);
            freeLists[r].inFree = (char *)malloc(sizeof(char) * numBlocks);
            freeLists[r].position = (int *)malloc(sizeof(int) * numBlocks);
            freeLists[r].count = 0;
            memset(freeLists[r].inFree, 0, sizeof(char) * numBlocks);
            for (int i = 0; i < numBlocks; ++i) freeLists[r].position[i] = -1;
        }
    }

    allocatedRankAtStart = (int *)malloc(sizeof(int) * totalPages);
    for (int i = 0; i < totalPages; ++i) allocatedRankAtStart[i] = 0;

    /* Start with a single free block at the top rank (if it fits exactly) */
    if (totalPages / pages_per_rank(gMaxRank) > 0) {
        push_block(gMaxRank, 0);
    }

    return OK;
}

void *alloc_pages(int rank) {
    if (rank < 1 || rank > gMaxRank) return ERR_PTR(-EINVAL);

    int s = rank;
    int donorRank = -1;
    for (; s <= gMaxRank; ++s) {
        if (freeLists[s].count > 0) {
            donorRank = s;
            break;
        }
    }
    if (donorRank == -1) {
        return ERR_PTR(-ENOSPC);
    }

    int blockIndex = pop_block(donorRank);
    /* Split down to requested rank, always allocate the left child, push right to free list */
    for (int r = donorRank - 1; r >= rank; --r) {
        int leftChild = blockIndex * 2;
        int rightChild = leftChild + 1;
        /* Right child becomes free at rank r */
        push_block(r, rightChild);
        blockIndex = leftChild;
    }

    int startPageIndex = blockIndex * pages_per_rank(rank);
    if (startPageIndex < 0 || startPageIndex >= totalPages) return ERR_PTR(-ENOSPC);
    allocatedRankAtStart[startPageIndex] = rank;

    return (void *)(basePtr + (int64_t)startPageIndex * PAGE_SIZE);
}

int return_pages(void *p) {
    if (p == NULL) return -EINVAL;
    if (basePtr == NULL || totalPages <= 0) return -EINVAL;

    int64_t offset = (char *)p - basePtr;
    if (offset < 0 || offset % PAGE_SIZE != 0) return -EINVAL;
    int pageIndex = (int)(offset / PAGE_SIZE);
    if (pageIndex < 0 || pageIndex >= totalPages) return -EINVAL;

    int rank = allocatedRankAtStart[pageIndex];
    if (rank <= 0) return -EINVAL; /* Not an allocated block start */

    /* Clear allocation mark */
    allocatedRankAtStart[pageIndex] = 0;

    int blockIndex = pageIndex / pages_per_rank(rank);
    int currentRank = rank;
    int currentIndex = blockIndex;

    /* Try to coalesce with buddy blocks up the tree */
    while (currentRank < gMaxRank) {
        int buddyIndex = currentIndex ^ 1; /* sibling within same rank */
        if (buddyIndex < 0 || buddyIndex >= freeLists[currentRank].numBlocks) break;
        if (!freeLists[currentRank].inFree[buddyIndex]) break;
        /* Remove buddy from free list and merge */
        remove_block(currentRank, buddyIndex);
        currentIndex = currentIndex / 2; /* parent index at next rank */
        currentRank += 1;
    }

    push_block(currentRank, currentIndex);
    return OK;
}

int query_ranks(void *p) {
    if (p == NULL) return -EINVAL;
    if (basePtr == NULL || totalPages <= 0) return -EINVAL;

    int64_t offset = (char *)p - basePtr;
    if (offset < 0 || offset % PAGE_SIZE != 0) return -EINVAL;
    int pageIndex = (int)(offset / PAGE_SIZE);
    if (pageIndex < 0 || pageIndex >= totalPages) return -EINVAL;

    int rank = allocatedRankAtStart[pageIndex];
    if (rank > 0) return rank; /* Allocated block start */

    /* For free pages, return the maximum rank of the containing free block */
    for (int r = gMaxRank; r >= 1; --r) {
        int blockIndex = pageIndex / pages_per_rank(r);
        if (blockIndex >= 0 && blockIndex < freeLists[r].numBlocks) {
            if (freeLists[r].inFree[blockIndex]) return r;
        }
    }

    /* The page is inside an allocated block but not at its start */
    return -EINVAL;
}

int query_page_counts(int rank) {
    if (rank < 1 || rank > gMaxRank) return -EINVAL;
    return freeLists[rank].count;
}
