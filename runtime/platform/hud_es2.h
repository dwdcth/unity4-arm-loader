#ifndef U4_HUD_H
#define U4_HUD_H

#include <GLES2/gl2.h>
#include <time.h>

typedef struct {
  struct timespec wall, cpu;
  unsigned frames;
  int cores, dirty;
  GLuint buffer;
  GLsizei vertices;
  char text[20];
} U4Hud;

void u4_hud_presented(U4Hud *hud, struct timespec now);
void u4_hud_draw(U4Hud *hud, GLint transform, float sx, float sy);

#endif
