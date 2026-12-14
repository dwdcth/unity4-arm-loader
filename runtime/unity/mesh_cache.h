#ifndef U4_MESH_H
#define U4_MESH_H

#include <GLES2/gl2.h>

typedef struct U4MeshCache U4MeshCache;
void u4_mesh_release(U4MeshCache *cache, int bound);
int u4_mesh_draw(U4MeshCache **cache, GLenum mode, GLsizei count, GLenum type,
                 const void *indices);

#endif
