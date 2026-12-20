/*
 *  This file is part of Permafrost Engine. 
 *  Copyright (C) 2017-2026 Eduard Permyakov 
 *
 *  Permafrost Engine is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation, either version 3 of the License, or
 *  (at your option) any later version.
 *
 *  Permafrost Engine is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License
 *  along with this program.  If not, see <http://www.gnu.org/licenses/>.
 * 
 *  Linking this software statically or dynamically with other modules is making 
 *  a combined work based on this software. Thus, the terms and conditions of 
 *  the GNU General Public License cover the whole combination. 
 *  
 *  As a special exception, the copyright holders of Permafrost Engine give 
 *  you permission to link Permafrost Engine with independent modules to produce 
 *  an executable, regardless of the license terms of these independent 
 *  modules, and to copy and distribute the resulting executable under 
 *  terms of your choice, provided that you also meet, for each linked 
 *  independent module, the terms and conditions of the license of that 
 *  module. An independent module is a module which is not derived from 
 *  or based on Permafrost Engine. If you modify Permafrost Engine, you may 
 *  extend this exception to your version of Permafrost Engine, but you are not 
 *  obliged to do so. If you do not wish to do so, delete this exception 
 *  statement from your version.
 *
 */

#ifndef GL_RENDER_H
#define GL_RENDER_H

#include "public/render.h"
#include "../map/public/tile.h"
#include "../lib/public/pf_math.h"

#include <GL/glew.h>

#include <stddef.h>
#include <stdbool.h>


#define DECAL_TUNIT      (GL_TEXTURE4)
#define NORM_ARRAY0_TUNIT (GL_TEXTURE6)   /* terrain normal-map arrays use units 6..9 */
#define TERRAIN_BAKE_TUNIT (GL_TEXTURE10)
#define POSE_BUFF_TUNINT (GL_TEXTURE11)
#define SPLAT_MAP_TUNIT  (GL_TEXTURE12)
#define SKYBOX_TUNIT     (GL_TEXTURE13)
#define HEIGHT_MAP_TUNIT (GL_TEXTURE14)
#define SHADOW_MAP_TUNIT (GL_TEXTURE15)
#define TILE_ATTRS_TUNIT (GL_TEXTURE16)
#define HORIZON_TUNIT    (GL_TEXTURE17)

struct render_private;
struct mesh;
struct vertex;
struct terrain_vert;
struct tile;
struct tile_desc;
struct map;
struct scene_borders;

/* General */

void   R_GL_InitChunk(struct render_private *priv, const char *shader, const struct terrain_vert *vbuff);
void   R_GL_InitObject(struct render_private *priv, const char *shader, const struct vertex *vbuff);
void   R_GL_FreeChunk(const struct mesh *mesh);
void   R_GL_DrawChunkTops(const struct render_private *priv, const mat4x4_t *model, GLuint prog);
void   R_GL_DrawChunkWith(const struct render_private *priv, const mat4x4_t *model, GLuint prog);
void   R_GL_GlobalConfig(void);
void   R_GL_SetViewport(int *x, int *y, int *w, int *h);

/* Borders */

void   R_GL_Borders_Begin(const struct scene_borders *borders);
void   R_GL_Borders_Draw(void);
/* The top faces of a section of the strip next to the map */
void   R_GL_Borders_DrawTops(int section, GLuint prog);
/* How far the water goes on past the map */
float  R_GL_Borders_WaterMargin(void);

/* Tile */

/* The vertices of a tile, blended with its neighbours. Relative to its chunk. */
void   R_GL_TileBuildVerts(const struct map *map, const struct tile_desc *td, struct terrain_vert *out);
void   R_GL_TileUpload(const struct render_private *priv, const struct terrain_vert *verts,
                       size_t first, size_t ntiles);

/* Shadows */

void   R_GL_InitShadows(void);
vec3_t R_GL_GetLightPos(void);
void   R_GL_SetLightSpaceTrans(const mat4x4_t *trans);
void   R_GL_ShadowMapBind(void);
void   R_GL_ShadowMapUseScene(void);

/* Water */

void   R_GL_SetClipPlane(vec4_t plane_eq);

/* Terrain */

void   R_GL_MapFogBindLast(GLuint tunit, GLuint shader_prog, const char *uname);
void   R_GL_MapUpdateFogClear(void);
bool   R_GL_TerrainBakeInit(void);
void   R_GL_TerrainBakeShutdown(void);
void   R_GL_TerrainBakeBind(void);

/* Skybox */

void   R_GL_SkyboxBind(void);
/* The colours of the skybox at the horizon, blurred, by direction. One with 
 * faces missing has none.
 */
bool   R_GL_SkyboxHasHorizon(void);
void   R_GL_SkyboxBindHorizon(void);
void   R_GL_DrawSkyboxScaled(const struct camera *cam, float *map_width, float *map_height);


#endif
