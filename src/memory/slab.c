#include "memory/slab.h"
#include "corm/types.h"
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* ── Slab allocator — multiple size classes with free lists ── */

/* Size classes: powers of 2 from 16 to 8192 */
#define CORM_SLAB_NUM_CLASSES 10
static const size_t corm_slab_class_sizes[] = {16, 32, 64, 128, 256, 512, 1024, 2048, 4096, 8192};

/* Link for free list — same layout for all classes */
typedef struct corm_slab_free_node {
    struct corm_slab_free_node* next;
} corm_slab_free_node_t;

typedef struct corm_slab_class {
    size_t                 obj_size;         /* Size of each object (aligned) */
    size_t                 objects_per_slab; /* How many objects per slab allocation */
    size_t                 slab_count;       /* Number of active slabs */
    size_t                 total_allocated;  /* Total objects across all slabs */
    size_t                 total_free;       /* Total free objects */
    corm_slab_free_node_t* free_list;        /* Head of free list */
    void**                 slabs;            /* Array of slab memory pointers */
    uint8_t**              bitmaps;          /* Per-slab allocation bitmasks */
} corm_slab_class_t;

typedef struct corm_slab_large_node {
    void*                        ptr;
    struct corm_slab_large_node* next;
} corm_slab_large_node_t;

struct corm_slab {
    corm_slab_class_t       classes[CORM_SLAB_NUM_CLASSES];
    corm_slab_large_node_t* large_list;
};

static void
slab_free_large_list(corm_slab_t* slab)
{
    corm_slab_large_node_t* node = slab->large_list;
    while (node) {
        corm_slab_large_node_t* next = node->next;
        free(node->ptr);
        free(node);
        node = next;
    }
    slab->large_list = NULL;
}

static inline size_t
slab_align(size_t n)
{
    return (n + 7u) & ~(size_t)7u;
}

static inline int
size_to_class(size_t size)
{
    if (size <= 16) {
        return 0;
    }
    if (size <= 32) {
        return 1;
    }
    if (size <= 64) {
        return 2;
    }
    if (size <= 128) {
        return 3;
    }
    if (size <= 256) {
        return 4;
    }
    if (size <= 512) {
        return 5;
    }
    if (size <= 1024) {
        return 6;
    }
    if (size <= 2048) {
        return 7;
    }
    if (size <= 4096) {
        return 8;
    }
    if (size <= 8192) {
        return 9;
    }
    return -1; /* Falls back to arena */
}

int
corm_slab_create(corm_slab_t** out_slab)
{
    if (!out_slab) {
        return CORM_ERR_NULL;
    }

    corm_slab_t* slab = (corm_slab_t*)calloc(1, sizeof(corm_slab_t));
    if (!slab) {
        return CORM_ERR_NOMEM;
    }

    for (int i = 0; i < CORM_SLAB_NUM_CLASSES; i++) {
        corm_slab_class_t* cls = &slab->classes[i];
        cls->obj_size = slab_align(corm_slab_class_sizes[i]);
        cls->objects_per_slab = CORM_SLAB_DEFAULT_OBJECTS;
        cls->slab_count = 0;
        cls->total_allocated = 0;
        cls->total_free = 0;
        cls->free_list = NULL;
        cls->slabs = NULL;
    }

    *out_slab = slab;
    return CORM_OK;
}

void
corm_slab_destroy(corm_slab_t* slab)
{
    if (!slab) {
        return;
    }

    for (int i = 0; i < CORM_SLAB_NUM_CLASSES; i++) {
        corm_slab_class_t* cls = &slab->classes[i];
        if (cls->bitmaps) {
            for (size_t j = 0; j < cls->slab_count; j++) {
                free(cls->bitmaps[j]);
            }
            free(cls->bitmaps);
        }
        if (cls->slabs) {
            for (size_t j = 0; j < cls->slab_count; j++) {
                free(cls->slabs[j]);
            }
            free(cls->slabs);
        }
    }
    slab_free_large_list(slab);
    free(slab);
}

/* Mark or clear allocated bit for `ptr` in `cls`. Returns true on valid slot. */
static bool
slab_set_alloc_bit(corm_slab_class_t* cls, const void* ptr, bool mark_alloc)
{
    uintptr_t p = (uintptr_t)ptr;
    size_t    total = cls->obj_size * cls->objects_per_slab;
    for (size_t j = 0; j < cls->slab_count; j++) {
        uintptr_t base = (uintptr_t)cls->slabs[j];
        if (p >= base && p - base < total) {
            size_t offset = (size_t)(p - base);
            if (offset % cls->obj_size != 0) {
                return false;
            }
            size_t  slot = offset / cls->obj_size;
            uint8_t mask = (uint8_t)(1U << (slot & 7U));
            if (mark_alloc) {
                cls->bitmaps[j][slot >> 3] |= mask;
                return true;
            }
            if ((cls->bitmaps[j][slot >> 3] & mask) == 0) {
                return false; /* Already free (double-free guard) */
            }
            cls->bitmaps[j][slot >> 3] &= (uint8_t)~mask;
            return true;
        }
    }
    return false;
}

/* Grow a slab for the given class — add `objects` more slots */
static int
slab_grow(corm_slab_t* slab, int class_idx, size_t objects)
{
    corm_slab_class_t* cls = &slab->classes[class_idx];
    size_t             old_count = cls->slab_count;
    size_t             new_count = old_count + 1;

    void** new_slabs = (void**)realloc(cls->slabs, new_count * sizeof(void*));
    if (!new_slabs) {
        return -1;
    }
    cls->slabs = new_slabs;

    uint8_t** new_bitmaps = (uint8_t**)realloc(cls->bitmaps, new_count * sizeof(uint8_t*));
    if (!new_bitmaps) {
        return -1;
    }
    cls->bitmaps = new_bitmaps;

    /* Allocate a new slab and its tracking bitmap */
    size_t   slab_size = cls->obj_size * objects;
    void*    mem = malloc(slab_size);
    size_t   bbytes = (objects - 1) / 8 + 1;
    uint8_t* bm = (uint8_t*)calloc(bbytes, 1);
    if (!mem || !bm) {
        free(mem);
        free(bm);
        return -1;
    }

    cls->slab_count = new_count;
    cls->slabs[old_count] = mem;
    cls->bitmaps[old_count] = bm;
    cls->total_allocated += objects;

    /* Build free list from the new slab's objects */
    cls->free_list = NULL;
    for (size_t i = objects; i > 0; i--) {
        corm_slab_free_node_t* node =
            (corm_slab_free_node_t*)((char*)mem + (i - 1) * cls->obj_size);
        node->next = cls->free_list;
        cls->free_list = node;
    }
    cls->total_free += objects;

    return 0;
}

void*
corm_slab_alloc(corm_slab_t* slab, size_t size)
{
    if (!slab || size == 0) {
        return NULL;
    }

    int cls_idx = size_to_class(size);
    if (cls_idx < 0) {
        /* Oversized: fall back to system allocator with lifecycle tracking */
        void*                   p = malloc(size);
        corm_slab_large_node_t* node =
            (corm_slab_large_node_t*)malloc(sizeof(corm_slab_large_node_t));
        if (!p || !node) {
            free(p);
            free(node);
            return NULL;
        }
        node->ptr = p;
        node->next = slab->large_list;
        slab->large_list = node;
        return p;
    }

    corm_slab_class_t* cls = &slab->classes[cls_idx];

    /* Need a new slab? */
    if (!cls->free_list) {
        if (slab_grow(slab, cls_idx, cls->objects_per_slab) != 0) {
            return NULL;
        }
    }

    corm_slab_free_node_t* node = cls->free_list;
    cls->free_list = node->next;
    cls->total_free--;
    slab_set_alloc_bit(cls, node, true);
    return (void*)node;
}

void
corm_slab_free(corm_slab_t* slab, void* ptr)
{
    if (!slab || !ptr) {
        return;
    }

    corm_slab_free_node_t* node = (corm_slab_free_node_t*)ptr;

    for (int i = 0; i < CORM_SLAB_NUM_CLASSES; i++) {
        corm_slab_class_t* cls = &slab->classes[i];
        if (cls->slabs && cls->bitmaps && slab_set_alloc_bit(cls, ptr, false)) {
            node->next = cls->free_list;
            cls->free_list = node;
            cls->total_free++;
            return;
        }
    }
    corm_slab_large_node_t** pp = &slab->large_list;
    while (*pp) {
        if ((*pp)->ptr == ptr) {
            corm_slab_large_node_t* victim = *pp;
            *pp = victim->next;
            free(victim->ptr);
            free(victim);
            return;
        }
        pp = &(*pp)->next;
    }
    /* ptr not from this slab or already freed — ignore */
}

void
corm_slab_reset(corm_slab_t* slab)
{
    if (!slab) {
        return;
    }

    slab_free_large_list(slab);

    for (int i = 0; i < CORM_SLAB_NUM_CLASSES; i++) {
        corm_slab_class_t* cls = &slab->classes[i];
        cls->free_list = NULL;
        cls->total_free = cls->total_allocated;
    }

    /* Rebuild free lists and clear allocation bitmaps for all slabs */
    for (int i = 0; i < CORM_SLAB_NUM_CLASSES; i++) {
        corm_slab_class_t* cls = &slab->classes[i];
        if (!cls->slabs) {
            continue;
        }

        size_t bbytes = (cls->objects_per_slab - 1) / 8 + 1;
        for (size_t j = 0; j < cls->slab_count; j++) {
            if (cls->bitmaps && cls->bitmaps[j]) {
                memset(cls->bitmaps[j], 0, bbytes);
            }
            char* base = (char*)cls->slabs[j];
            for (size_t k = cls->objects_per_slab; k > 0; k--) {
                corm_slab_free_node_t* node =
                    (corm_slab_free_node_t*)(base + (k - 1) * cls->obj_size);
                node->next = cls->free_list;
                cls->free_list = node;
            }
        }
    }
}

size_t
corm_slab_used(const corm_slab_t* slab)
{
    if (!slab) {
        return 0;
    }
    size_t total = 0;
    for (int i = 0; i < CORM_SLAB_NUM_CLASSES; i++) {
        total += slab->classes[i].total_allocated - slab->classes[i].total_free;
    }
    return total;
}
