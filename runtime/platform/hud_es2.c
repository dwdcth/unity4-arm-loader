/* X35S performance overlay. Rebuild the glyphs once per second, never read
 * the framebuffer or open /proc in the render loop. */
#include "hud_es2.h"
#include <stdio.h>
#include <unistd.h>

static double elapsed(struct timespec a, struct timespec b) {
  return (a.tv_sec - b.tv_sec) + (a.tv_nsec - b.tv_nsec) * 1e-9;
}

void u4_hud_presented(U4Hud *hud, struct timespec now) {
  if (!hud->cores) {
    long cores = sysconf(_SC_NPROCESSORS_ONLN);
    hud->cores = cores > 0 ? cores : 1;
    hud->wall = now;
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &hud->cpu);
    return;
  }
  hud->frames++;
  double seconds = elapsed(now, hud->wall);
  if (seconds < 1.0) return;
  struct timespec cpu;
  if (clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &cpu) != 0) return;
  /* Includes UnityMain, the graphics worker and all other game threads.
   * Four busy cores on the RK3566 correspond to 100%. */
  double percent = 100.0 * elapsed(cpu, hud->cpu) / (seconds * hud->cores);
  if (percent > 100) percent = 100;
  snprintf(hud->text, sizeof hud->text, "FPS %4.1f  CPU%3.0f%%",
           hud->frames / seconds, percent);
  hud->dirty = 1;
  hud->wall = now;
  hud->cpu = cpu;
  hud->frames = 0;
}

/* 5 x 7 glyphs, one bit per pixel. Each horizontal run is one rectangle. */
static const unsigned char glyphs['U'+1][7] = {
  ['0'] = {14,17,19,21,25,17,14}, ['1'] = {4,12,4,4,4,4,14},
  ['2'] = {14,17,1,2,4,8,31},     ['3'] = {30,1,1,14,1,1,30},
  ['4'] = {2,6,10,18,31,2,2},     ['5'] = {31,16,16,30,1,1,30},
  ['6'] = {14,16,16,30,17,17,14}, ['7'] = {31,1,2,4,8,8,8},
  ['8'] = {14,17,17,14,17,17,14}, ['9'] = {14,17,17,15,1,1,14},
  ['C'] = {15,16,16,16,16,16,15}, ['F'] = {31,16,16,30,16,16,16},
  ['P'] = {30,17,17,30,16,16,16}, ['S'] = {15,16,16,14,1,1,30},
  ['U'] = {17,17,17,17,17,17,14}, ['%'] = {25,25,2,4,8,19,19},
  ['.'] = {0,0,0,0,0,12,12}
};

typedef struct { GLbyte x, y, shade; } Vertex;

static void rect(Vertex *v, int x, int y, int w, int h, int shade) {
  v[0] = (Vertex){x,y,shade};
  v[1] = (Vertex){x+w,y,shade};
  v[2] = (Vertex){x,y+h,shade};
  v[3] = v[2];
  v[4] = v[1];
  v[5] = (Vertex){x+w,y+h,shade};
}

static void update_buffer(U4Hud *hud) {
  Vertex mesh[6 * (1 + sizeof hud->text * 7 * 3)];
  int n = 6, x = 3;
  for (const char *s = hud->text; *s; ++s) {
    unsigned c = (unsigned char)*s;
    if (c > 'U') continue;
    for (int row = 0; row < 7; ++row) {
      int bits = glyphs[c][row];
      for (int col = 0; col < 5;) {
        int start = col++;
        if (!(bits & (16 >> start))) continue;
        while (col < 5 && (bits & (16 >> col))) ++col;
        rect(mesh+n, x+start, 2+row, col-start, 1, 1);
        n += 6;
      }
    }
    x += c == ' ' || c == '.' ? 4 : 6;
  }
  rect(mesh, 0, 0, x+2, 11, -1);
  glBufferData(GL_ARRAY_BUFFER, n * sizeof(Vertex), mesh, GL_DYNAMIC_DRAW);
  hud->vertices = n;
  hud->dirty = 0;
}

/* Called inside the pointer pass, which owns attribute 0 and saves GL state. */
void u4_hud_draw(U4Hud *hud, GLint transform, float sx, float sy) {
  if (!hud->text[0]) return;
  if (!hud->buffer) glGenBuffers(1, &hud->buffer);
  if (!hud->buffer) return;
  glBindBuffer(GL_ARRAY_BUFFER, hud->buffer);
  if (hud->dirty) update_buffer(hud);
  GLint sr, dr, sa, da, eqr, eqa;
  glGetIntegerv(GL_BLEND_SRC_RGB, &sr);
  glGetIntegerv(GL_BLEND_DST_RGB, &dr);
  glGetIntegerv(GL_BLEND_SRC_ALPHA, &sa);
  glGetIntegerv(GL_BLEND_DST_ALPHA, &da);
  glGetIntegerv(GL_BLEND_EQUATION_RGB, &eqr);
  glGetIntegerv(GL_BLEND_EQUATION_ALPHA, &eqa);
  glEnable(GL_BLEND);
  glBlendEquation(GL_FUNC_ADD);
  glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
  glUniform4f(transform, 6*sx-1, 6*sy+1, 2*sx, 2*sy);
  glVertexAttribPointer(0, 3, GL_BYTE, GL_FALSE, sizeof(Vertex), NULL);
  glDrawArrays(GL_TRIANGLES, 0, hud->vertices);
  glBlendFuncSeparate(sr, dr, sa, da);
  glBlendEquationSeparate(eqr, eqa);
  glDisable(GL_BLEND);
}
