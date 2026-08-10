#include "corm/slab.h"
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
} corm_slab_class_t;

struct corm_slab {
    corm_slab_class_t classes[CORM_SLAB_NUM_CLASSES];
};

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
        return -1;
    }

    corm_slab_t* slab = (corm_slab_t*)calloc(1, sizeof(corm_slab_t));
    if (!slab) {
        return -2;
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
    return 0;
}

void
corm_slab_destroy(corm_slab_t* slab)
{
    if (!slab) {
        return;
    }

    for (int i = 0; i < CORM_SLAB_NUM_CLASSES; i++) {
        corm_slab_class_t* cls = &slab->classes[i];
        if (cls->slabs) {
            for (size_t j = 0; j < cls->slab_count; j++) {
                free(cls->slabs[j]);
            }
            free(cls->slabs);
        }
    }
    free(slab);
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
    cls->slab_count = new_count;

    /* Allocate a new slab */
    size_t slab_size = cls->obj_size * objects;
    void*  mem = malloc(slab_size);
    if (!mem) {
        cls->slab_count = old_count;
        return -1;
    }

    cls->slabs[old_count] = mem;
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
        /* Oversized: fall back to system allocator */
        return malloc(size);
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
        /* Check if ptr falls within any active slab of this class */
        if (cls->slabs) {
            for (size_t j = 0; j < cls->slab_count; j++) {
                char* base = (char*)cls->slabs[j];
                char* p = (char*)ptr;
                if (p >= base && p < base + cls->obj_size * cls->objects_per_slab) {
                    if ((p - base) % cls->obj_size != 0) {
                        return; /* Misaligned — not from this slab */
                    }
                    node->next = cls->free_list;
                    cls->free_list = node;
                    cls->total_free++;
                    return;
                }
            }
        }
    }
    /* ptr not from this slab — ignore */
}

void
corm_slab_reset(corm_slab_t* slab)
{
    if (!slab) {
        return;
    }

    for (int i = 0; i < CORM_SLAB_NUM_CLASSES; i++) {
        corm_slab_class_t* cls = &slab->classes[i];
        cls->free_list = NULL;
        cls->total_free = cls->total_allocated;
    }

    /* Rebuild free lists for all slabs */
    for (int i = 0; i < CORM_SLAB_NUM_CLASSES; i++) {
        corm_slab_class_t* cls = &slab->classes[i];
        if (!cls->slabs) {
            continue;
        }

        for (size_t j = 0; j < cls->slab_count; j++) {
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
