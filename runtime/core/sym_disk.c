/* round-311: scene-wide ParticleSystem discovery, split out of main.c —
 * main.c had grown past an assembler literal-pool distance limit in its
 * naked ARM hooks (pc-relative fixup overflow), so these statics live
 * here. Everything resolves libmono symbols per-module via u4_sym_in_mod
 * (so_find_addr_safe only sees the LAST so_load'ed module's dynsym, which
 * is why mono_object_get_class silently resolved to NULL and
 * Camera.allCameras fell back to main-only). */
#include <elf.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern void *u4_mod_base(const char *name);
extern const char *u4_mod_path(const char *name);
extern void *(*u4_findobjsof)(void *);
extern void *(*u4_mono_strnew)(void *, const char *);
extern void *(*u4_mono_domget)(void);

uintptr_t u4_sym_in_mod(const char *mod, const char *symbol) {
  void *base = u4_mod_base(mod);
  const char *path = u4_mod_path(mod);
  if (!base || !path) return 0;
  /* so_load maps ONLY the PT_LOAD segments into the heap arena; the
   * section headers (.dynsym lives in a non-alloc section) never reach
   * memory. Parse the on-disk file instead and translate st_value
   * (a vaddr) through the recorded load base. */
  FILE *f = fopen(path, "rb");
  if (!f) return 0;
  Elf32_Ehdr eh;
  if (fread(&eh, sizeof eh, 1, f) != 1 || memcmp(eh.e_ident, ELFMAG, 4)) {
    fclose(f); return 0;
  }
  Elf32_Shdr *sh = malloc(eh.e_shnum * sizeof *sh);
  if (!sh) { fclose(f); return 0; }
  fseek(f, eh.e_shoff, SEEK_SET);
  if (fread(sh, sizeof *sh, eh.e_shnum, f) != (size_t)eh.e_shnum) {
    free(sh); fclose(f); return 0;
  }
  uintptr_t found = 0;
  for (int i = 0; i < eh.e_shnum && !found; i++) {
    if (sh[i].sh_type != SHT_DYNSYM) continue;
    int si = sh[i].sh_link;
    if (si >= eh.e_shnum) continue;
    char *str = malloc(sh[si].sh_size);
    Elf32_Sym *sy = malloc(sh[i].sh_size);
    if (!str || !sy) { free(str); free(sy); continue; }
    fseek(f, sh[si].sh_offset, SEEK_SET);
    if (fread(str, 1, sh[si].sh_size, f) != sh[si].sh_size) {
      free(str); free(sy); continue;
    }
    fseek(f, sh[i].sh_offset, SEEK_SET);
    if (fread(sy, 1, sh[i].sh_size, f) == sh[i].sh_size) {
      size_t nsym = sh[i].sh_size / sizeof *sy;
      for (size_t j = 0; j < nsym && !found; j++) {
        if (sy[j].st_name < sh[si].sh_size && sy[j].st_value &&
            !strcmp(str + sy[j].st_name, symbol))
          found = (uintptr_t)base + sy[j].st_value;
      }
    }
    free(str); free(sy);
  }
  free(sh);
  fclose(f);
  return found;
}

/* System.Type object for a managed type name, obtained by invoking the
 * managed System.Type::GetType(string) through mono_runtime_invoke —
 * mono_reflection_type_from_name exists in libmono's rodata but is NOT in
 * the exported dynsym of this build. Cached per name (8 slots). */
static void *u4_type_object(const char *type_name) {
  static struct { const char *name; void *obj; } cache[8];
  for (int i = 0; i < 8; i++)
    if (cache[i].name && !strcmp(cache[i].name, type_name))
      return cache[i].obj;
  void *cached = NULL;
  void *(*cfn)(void *, const char *, const char *) =
      (void *(*)(void *, const char *, const char *))u4_sym_in_mod("libmono", "mono_class_from_name");
  void *(*corlib)(void) =
      (void *(*)(void))u4_sym_in_mod("libmono", "mono_get_corlib");
  void *(*mfn)(void *, const char *, int) =
      (void *(*)(void *, const char *, int))u4_sym_in_mod("libmono", "mono_class_get_method_from_name");
  void *(*inv)(void *, void *, void **, void **) =
      (void *(*)(void *, void *, void **, void **))u4_sym_in_mod("libmono", "mono_runtime_invoke");
  if (!cfn || !corlib || !mfn || !inv || !u4_mono_strnew || !u4_mono_domget)
    return NULL;
  void *klass = cfn(corlib(), "System", "Type");
  if (!klass) return NULL;
  void *m = mfn(klass, "GetType", 1);
  if (!m) return NULL;
  void *dom = u4_mono_domget();
  if (!dom) return NULL;
  char full[96];
  snprintf(full, sizeof full, "%s, UnityEngine", type_name);
  void *params[1] = { u4_mono_strnew(dom, full) };
  void *exc = NULL;
  cached = inv(m, NULL, params, &exc);
  if (exc) cached = NULL;
  for (int i = 0; i < 8; i++)
    if (!cache[i].name) { cache[i].name = type_name; cache[i].obj = cached; break; }
  return cached;
}

/* All live ParticleSystems via Object.FindObjectsOfType(Type). Element
 * offset self-verified by requiring EVERY element's class name to read
 * "ParticleSystem". Returns 0 (caller falls back to the camera-root tree
 * walk) when any link is missing. */
/* type_name "UnityEngine.ParticleSystem" keeps the strict every-element
 * class check; any other name accepts every non-NULL element (the strict
 * check only holds for sealed leaf enumerations, not for MonoBehaviour). */
int u4_find_all_of_type(const char *type_name, void **out, int cap) {
  static int nerr;
  int strict = !strcmp(type_name, "UnityEngine.ParticleSystem");
  if (!u4_findobjsof || cap <= 0) {
    if (nerr++ < 6) fprintf(stderr, "[findall] no icall=%d\n",
                            u4_findobjsof != NULL);
    return 0;
  }
  void *(*objclass)(void *) =
      (void *(*)(void *))u4_sym_in_mod("libmono", "mono_object_get_class");
  const char *(*clsname)(void *) =
      (const char *(*)(void *))u4_sym_in_mod("libmono", "mono_class_get_name");
  if (!objclass || !clsname) {
    if (nerr++ < 6) fprintf(stderr, "[findall] syms objclass=%p "
                            "clsname=%p\n", (void *)objclass,
                            (void *)clsname);
    return 0;
  }
  void *rtype = u4_type_object(type_name);
  if (!rtype) {
    if (nerr++ < 6) fprintf(stderr, "[findall] no Type object for %s\n",
                            type_name);
    return 0;
  }
  void *arr = u4_findobjsof(rtype);
  if (!arr) {
    if (nerr++ < 6) fprintf(stderr, "[ps] findall: icall returned NULL\n");
    return 0;
  }
  int n = *(int *)((char *)arr + 0x0c); /* mono 2.x vector length */
  if (n < 0 || n > 4096) {
    if (nerr++ < 6) fprintf(stderr, "[ps] findall: bad count %d\n", n);
    return 0;
  }
  for (int oi = 0; oi < 3; oi++) {
    static const unsigned off[3] = {0x10, 0x0c, 0x14};
    int ok = 0, bad = 0, m = 0;
    for (int i = 0; i < n; i++) {
      void *ps = *(void **)((char *)arr + off[oi] + (size_t)i * 4);
      if (!ps) continue;
      if (strict) {
        void *klass = objclass(ps);
        const char *cn = klass ? clsname(klass) : NULL;
        if (cn && strcmp(cn, "ParticleSystem") == 0) {
          if (ok < cap) out[m++] = ps;
          ok++;
        } else bad++;
      } else {
        if (ok < cap) out[m++] = ps;
        ok++;
      }
    }
    if (ok && (!strict || !bad)) {
      if (nerr++ < 6) fprintf(stderr, "[findall] %s: %d objects "
                              "(elem_off=0x%x)\n", type_name, ok, off[oi]);
      return m;
    }
  }
  if (nerr++ < 6) fprintf(stderr, "[findall] elem verify failed %s n=%d\n",
                          type_name, n);
  return 0;
}
