/* Unity 4 reuses its client array pointers for different meshes. Panfrost
 * otherwise stages the entire interleaved span once per attribute per draw.
 *
 * round-310 v2: the 6-slot ring thrashed 100% on level 26 (~14 large
 * client meshes per frame). Now: 32 vertex / 64 index LRU slots with a
 * combined byte budget, CRC + head/tail fingerprints instead of full
 * compares on the hit path, no glGetBufferParameteriv pipeline stall on
 * the miss path, and a wider stride/count admission (was stride==36|52,
 * count>=2400 — which excluded 94.5% of the town's draws).
 * Behavior-safe by construction: a hit requires the exact byte size AND
 * matching CRC32 AND matching first/last 64 bytes, so any data Unity
 * wrote through a reused pointer still forces an honest re-upload. */
#include "mesh_cache.h"
#include <arm_neon.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

enum {
  VERTEX_SLOTS = 32,
  INDEX_SLOTS = 64,
  MAX_ATTRIBS = 16,
  VERTEX_BUDGET = 12u * 1024u * 1024u, /* combined cap, 1GB-device safe */
  INDEX_BUDGET = 2u * 1024u * 1024u,
  MAX_MESH_BYTES = 2u * 1024u * 1024u, /* per-mesh vertex span cap */
  MIN_DRAW_COUNT = 512,
  MAX_DRAW_COUNT = 49152,
};

typedef struct {
  GLuint id;
  size_t size;
  unsigned char *data;
  unsigned first, last; /* index buffer only */
  unsigned long used;   /* LRU stamp */
} Buffer;

struct U4MeshCache {
  Buffer vertices[VERTEX_SLOTS];
  Buffer indices[INDEX_SLOTS];
  size_t vertex_bytes, index_bytes;
  unsigned long stamp;
  GLint max_attribs;
};

typedef struct {
  GLuint index;
  GLint size, type, normalized, stride;
  void *pointer;
} Attribute;

void u4_mesh_release(U4MeshCache *cache, int bound) {
  if (!cache) return;
  /* The GL context owns the buffer names and may already be unbound here. */
  for (int i = 0; i < VERTEX_SLOTS; i++) {
    if (bound) glDeleteBuffers(1, &cache->vertices[i].id);
    free(cache->vertices[i].data);
  }
  for (int i = 0; i < INDEX_SLOTS; i++) {
    if (bound) glDeleteBuffers(1, &cache->indices[i].id);
    free(cache->indices[i].data);
  }
  free(cache);
}

/* Full-byte NEON equality — the only correct hit test (round-297 lesson:
 * Unity reuses pointers with new contents). v2.1: this replaces the v2
 * CRC fingerprint experiment, which forced a full-data software hash on
 * EVERY lookup (the compiler emits no hardware CRC for our armhf baseline)
 * and cost ~4.5ms/frame on level 26. NEON compares ~32B/cycle and
 * short-circuits on the first difference. */
static int same_data(const unsigned char *a, const unsigned char *b, size_t size) {
  if (size < 64) return !memcmp(a, b, size);
  if (memcmp(a, b, 64)) return 0;
  uint8x16_t diff0 = vdupq_n_u8(0), diff1 = diff0;
  size_t i = 64;
  for (; i + 32 <= size; i += 32) {
    diff0 = vorrq_u8(diff0, veorq_u8(vld1q_u8(a+i), vld1q_u8(b+i)));
    diff1 = vorrq_u8(diff1, veorq_u8(vld1q_u8(a+i+16), vld1q_u8(b+i+16)));
  }
  uint8x16_t diff = vorrq_u8(diff0, diff1);
  uint64x1_t any = vreinterpret_u64_u8(vorr_u8(vget_low_u8(diff), vget_high_u8(diff)));
  return !vget_lane_u64(any, 0) && !memcmp(a+i, b+i, size-i);
}

static int looks_same(const Buffer *slot, const void *data, size_t size) {
  return slot->size == size && same_data(slot->data, data, size);
}

static void drop_slot(GLenum target, Buffer *slot, size_t *budget, int bound_ctx) {
  (void)target; (void)bound_ctx; /* names are freed only via u4_mesh_release */
  if (slot->data) { free(slot->data); *budget -= slot->size; }
  slot->data = NULL; slot->size = 0;
}

/* Enforce the combined budget by evicting the least-recently-used slots. */
static void trim_budget(Buffer *slots, unsigned count, size_t *budget,
                        size_t limit) {
  while (*budget > limit) {
    unsigned victim = 0;
    unsigned long oldest = ~0ul;
    int any = 0;
    for (unsigned i = 0; i < count; i++) {
      if (slots[i].size && slots[i].used < oldest) { oldest = slots[i].used; victim = i; any = 1; }
    }
    if (!any) break;
    drop_slot(0, &slots[victim], budget, 1);
  }
}

static Buffer *bind_data(GLenum target, Buffer *slots, unsigned count,
                         size_t *budget, size_t limit, const void *data,
                         size_t size, unsigned long stamp) {
  for (unsigned i = 0; i < count; i++) {
    Buffer *slot = &slots[i];
    if (slot->size == size && looks_same(slot, data, size)) {
      slot->used = stamp;
      glBindBuffer(target, slot->id);
      return slot;
    }
  }
  /* miss: prefer an empty slot, else evict the LRU one */
  Buffer *slot = NULL;
  for (unsigned i = 0; i < count; i++) {
    if (!slots[i].size) { slot = &slots[i]; break; }
  }
  if (!slot) {
    unsigned victim = 0;
    unsigned long oldest = ~0ul;
    for (unsigned i = 0; i < count; i++)
      if (slots[i].used < oldest) { oldest = slots[i].used; victim = i; }
    slot = &slots[victim];
    drop_slot(target, slot, budget, 1);
  }
  unsigned char *copy = realloc(slot->data, size);
  if (!copy) return 0;
  slot->data = copy;
  slot->size = 0;
  if (!slot->id) glGenBuffers(1, &slot->id);
  if (!slot->id) return 0;
  glBindBuffer(target, slot->id);
  glBufferData(target, size, data, GL_STATIC_DRAW);
  /* round-310: no glGetBufferParameteriv here — it stalls the pipeline and
   * glBufferData honoring its size argument is the GLES contract; a failed
   * alloc surfaces through GL error state just like before. */
  memcpy(copy, data, size);
  slot->size = size;
  slot->used = stamp;
  *budget += size;
  trim_budget(slots, count, budget, limit);
  if (slot->size != size) return 0; /* evicted by our own trim (limit too small) */
  if (target == GL_ELEMENT_ARRAY_BUFFER) {
    const GLushort *ix = data;
    slot->first = UINT16_MAX;
    slot->last = 0;
    for (size_t i = 0; i < size / sizeof *ix; ++i) {
      if (ix[i] < slot->first) slot->first = ix[i];
      if (ix[i] > slot->last) slot->last = ix[i];
    }
  }
  return slot;
}

/* Collect only enabled attributes backed by client memory. Leave Unity's
 * existing VBO attributes alone, including any bindings on other streams.
 * round-311: the imports.c attrib-shadow experiment was REVERTED after a
 * device SIG11 (battle2 run): Unity resolves part of its GL entry points
 * through eglGetProcAddress and bypasses our import table, so the shadow
 * went stale, a VBO offset was mistaken for a client pointer (mesh hits
 * fell 5/53 -> 0/1607 right before the NULL deref). Back to the real —
 * and authoritative — glGetVertexAttribiv queries. The widened stride
 * admission from round-310 stays. */
static int client_layout(const U4MeshCache *cache, Attribute *attrs,
                         uintptr_t *base, size_t *width) {
  uintptr_t end = 0;
  int n = 0;
  *base = UINTPTR_MAX;
  for (int i = 0; i < cache->max_attribs; i++) {
    GLint enabled, buffer;
    glGetVertexAttribiv(i, GL_VERTEX_ATTRIB_ARRAY_ENABLED, &enabled);
    if (!enabled) continue;
    glGetVertexAttribiv(i, GL_VERTEX_ATTRIB_ARRAY_BUFFER_BINDING, &buffer);
    if (buffer) continue;
    Attribute *a = &attrs[n++];
    a->index = i;
    glGetVertexAttribiv(i, GL_VERTEX_ATTRIB_ARRAY_SIZE, &a->size);
    glGetVertexAttribiv(i, GL_VERTEX_ATTRIB_ARRAY_TYPE, &a->type);
    glGetVertexAttribiv(i, GL_VERTEX_ATTRIB_ARRAY_NORMALIZED, &a->normalized);
    glGetVertexAttribiv(i, GL_VERTEX_ATTRIB_ARRAY_STRIDE, &a->stride);
    glGetVertexAttribPointerv(i, GL_VERTEX_ATTRIB_ARRAY_POINTER, &a->pointer);
    if (!a->pointer || a->size < 1 || a->size > 4 ||
        a->stride < 12 || a->stride > 64 || (a->stride & 3) ||
        a->stride != attrs[0].stride) return -1;
    if (a->type != GL_FLOAT && a->type != GL_UNSIGNED_BYTE &&
        a->type != 0x140b /* GL_HALF_FLOAT */) return -1;
    size_t bytes = a->size * (a->type == GL_FLOAT ? sizeof(float) : 2);
    uintptr_t address = (uintptr_t)a->pointer;
    if (address < *base) *base = address;
    if (address + bytes > end) end = address + bytes;
  }
  if (n) {
    *width = end - *base;
    if (*width > (size_t)attrs[0].stride) return -1;
  }
  return n;
}

int u4_mesh_draw(U4MeshCache **state, GLenum mode, GLsizei count, GLenum type,
                 const void *indices) {
  /* round-311 lever-C: single-variable A/B switch — U4_MESH_CACHE=0
   * bypasses the cache entirely so every scene can be measured with and
   * without it (the round-310 parity result says the cache neither helps
   * nor hurts lvl26/town; this quantifies it per scene). */
  static int cache_enabled = -1;
  if (cache_enabled < 0) {
    const char *v = getenv("U4_MESH_CACHE");
    cache_enabled = !(v && *v && strcmp(v, "0") == 0);
  }
  if (!cache_enabled) return 0;
  if ((mode != GL_TRIANGLES && mode != GL_TRIANGLE_STRIP) ||
      type != GL_UNSIGNED_SHORT || count < MIN_DRAW_COUNT ||
      count > MAX_DRAW_COUNT || !indices || ((uintptr_t)indices & 1)) return 0;
  GLint element_buffer, array_buffer;
  glGetIntegerv(GL_ELEMENT_ARRAY_BUFFER_BINDING, &element_buffer);
  if (element_buffer) return 0; /* indices would be an offset, not a pointer */
  if (!*state) {
    *state = calloc(1, sizeof **state);
    if (!*state) return 0;
    glGetIntegerv(GL_MAX_VERTEX_ATTRIBS, &(*state)->max_attribs);
  }
  U4MeshCache *cache = *state;
  if (cache->max_attribs < 1 || cache->max_attribs > MAX_ATTRIBS) return 0;
  Attribute attrs[MAX_ATTRIBS];
  uintptr_t base;
  size_t width = 0;
  int n = client_layout(cache, attrs, &base, &width);
  if (n < 0) return 0;
  glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &array_buffer);
  cache->stamp++;
  Buffer *ix = bind_data(GL_ELEMENT_ARRAY_BUFFER, cache->indices, INDEX_SLOTS,
                         &cache->index_bytes, INDEX_BUDGET, indices,
                         count * sizeof(GLushort), cache->stamp);
  int ready = ix != NULL;
  if (ready && n) {
    size_t bytes = ix->last * attrs[0].stride + width;
    ready = !ix->first && bytes <= MAX_MESH_BYTES &&
            bind_data(GL_ARRAY_BUFFER, cache->vertices, VERTEX_SLOTS,
                      &cache->vertex_bytes, VERTEX_BUDGET, (const void *)base,
                      bytes, cache->stamp);
  }
  if (ready) {
    for (int i = 0; i < n; i++) {
      Attribute *a = &attrs[i];
      glVertexAttribPointer(a->index, a->size, a->type, a->normalized, a->stride,
                            (void *)((uintptr_t)a->pointer - base));
    }
    glDrawElements(mode, count, type, NULL);
    if (n) {
      glBindBuffer(GL_ARRAY_BUFFER, 0);
      for (int i = 0; i < n; i++) {
        Attribute *a = &attrs[i];
        glVertexAttribPointer(a->index, a->size, a->type, a->normalized,
                              a->stride, a->pointer);
      }
    }
  }
  if (n) glBindBuffer(GL_ARRAY_BUFFER, array_buffer);
  glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
  return ready;
}
