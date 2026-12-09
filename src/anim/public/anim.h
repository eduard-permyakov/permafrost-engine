/*
 *  This file is part of Permafrost Engine. 
 *  Copyright (C) 2017-2023 Eduard Permyakov 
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

#ifndef ANIM_H
#define ANIM_H

#include "../../lib/public/pf_math.h"

#include <stddef.h>
#include <stdio.h>
#include <stdbool.h>

#include <SDL.h> /* for SDL_RWops */

struct pfobj_hdr;
struct pfobj_cache;
struct skeleton;
struct anim_data;

enum anim_mode{
    ANIM_MODE_LOOP,
    ANIM_MODE_ONCE,
    /* Played once, and the last frame held until another clip is set */
    ANIM_MODE_ONCE_HOLD,
};

/* Data needed by the animation shader to 
 * access the pose matrices for the entity.
 */
struct anim_pose_data_desc{
    uint32_t inv_bind_pose_offset;
    uint32_t curr_pose_offset;
};

/*###########################################################################*/
/* ANIM GENERAL                                                              */
/*###########################################################################*/

/* ---------------------------------------------------------------------------
 * Set the animation clip that will play when no other animation clips are active.
 * ---------------------------------------------------------------------------
 */
void                   A_SetIdleClip(uint32_t uid, const char *name, 
                                     unsigned key_fps);

/* ---------------------------------------------------------------------------
 * If anim_mode is 'ANIM_MODE_ONCE', the entity will fire an 'EVENT_ANIM_FINISHED'
 * event and go back to playing the 'idle' animtion once the clip has played once. 
 * Otherwise, it will keep looping the clip.
 * ---------------------------------------------------------------------------
 */
void                   A_SetActiveClip(uint32_t uid, const char *name, 
                                       enum anim_mode mode, unsigned key_fps);

/* ---------------------------------------------------------------------------
 * Retreive a copy of the state needed to render an animated entity.
 * ---------------------------------------------------------------------------
 */
void                   A_GetRenderState(uint32_t uid, struct anim_pose_data_desc *out_desc);

/* ---------------------------------------------------------------------------
 * Retreive a copy of the state of the first sample of the first animation clip.
 * ---------------------------------------------------------------------------
 */
void                   A_GetDefaultPoseRenderState(struct anim_data *data, 
                                                   struct anim_pose_data_desc *out_desc);

/* ---------------------------------------------------------------------------
 * Simple utility to get a reference to the skeleton structure in its' default
 * bind pose. The skeleton structure shoould not be modified or freed.
 * ---------------------------------------------------------------------------
 */
const struct skeleton *A_GetBindSkeleton(uint32_t uid);

/* ---------------------------------------------------------------------------
 * Create a new skeleton for the current frame of the active clip.
 *
 * Note that this is a _debugging_ function, creating a skeleton to render based
 * on context. It will allocate a new buffer for the skeleton, which should be 
 * 'free'd by the caller. It should _not_ be called outside of debugging.
 * ---------------------------------------------------------------------------
 */
const struct skeleton *A_GetCurrPoseSkeleton(uint32_t uid);

/* ---------------------------------------------------------------------------
 * Returns a pointer to the AABB for the current sample. The pointer should 
 * not be freed. 
 * ---------------------------------------------------------------------------
 */
const struct aabb     *A_GetCurrPoseAABB(uint32_t uid);

/* ---------------------------------------------------------------------------
 * Get the index of the current animation frame.
 * ---------------------------------------------------------------------------
 */
int                    A_GetCurrFrameIndex(uint32_t uid);

/* ---------------------------------------------------------------------------
 * Get the index of the currently active animation clip.
 * ---------------------------------------------------------------------------
 */
int                    A_GetCurrClipIndex(uint32_t uid);

/* ---------------------------------------------------------------------------
 * Get the mode the currently active animation clip plays in.
 * ---------------------------------------------------------------------------
 */
enum anim_mode         A_GetCurrMode(uint32_t uid);

/* ---------------------------------------------------------------------------
 * Get the number of animation clips held by the model data.
 * ---------------------------------------------------------------------------
 */
unsigned               A_GetNumClips(const struct anim_data *data);

/* ---------------------------------------------------------------------------
 * Get the number of frames in the clip at the specified index.
 * ---------------------------------------------------------------------------
 */
unsigned               A_GetClipFrameCount(const struct anim_data *data, int clip_idx);

/* ---------------------------------------------------------------------------
 * Returns a pointer to the AABB for the specified sample. The pointer should
 * not be freed.
 * ---------------------------------------------------------------------------
 */
const struct aabb     *A_GetClipFrameAABB(const struct anim_data *data, int clip_idx,
                                          int frame_idx);

/* ---------------------------------------------------------------------------
 * Retreive the state needed to render an arbitrary (clip, frame) pose of the
 * model, without requiring an entity.
 * ---------------------------------------------------------------------------
 */
bool                   A_GetPoseDesc(const struct anim_data *data, int clip_idx,
                                     int frame_idx, struct anim_pose_data_desc *out);

/* ---------------------------------------------------------------------------
 * Try to get the current pose matrix for the specified bone.
 * ---------------------------------------------------------------------------
 */
bool                   A_GetBoneCurrPoseMat(uint32_t uid, const char *bone, mat4x4_t *out_pose);

/* ---------------------------------------------------------------------------
 * Get the name of the idle clip for the entity. The returned string must
 * not be freed.
 * ---------------------------------------------------------------------------
 */
const char            *A_GetIdleClip(uint32_t uid);

/* ---------------------------------------------------------------------------
 * Get the name of the idle clip for the entity. The returned string must
 * not be freed.
 * ---------------------------------------------------------------------------
 */
const char            *A_GetCurrClip(uint32_t uid);

/* ---------------------------------------------------------------------------
 * Get the name of the clip at a specific index.
 * ---------------------------------------------------------------------------
 */
const char            *A_GetClip(uint32_t uid, int idx);

/* ---------------------------------------------------------------------------
 * Returns true if the entity has the animation clip with the specified name.
 * ---------------------------------------------------------------------------
 */
bool                   A_HasClip(uint32_t uid, const char *name);

/* ---------------------------------------------------------------------------
 * Serialize the animation context for the entity to the stream.
 * ---------------------------------------------------------------------------
 */
bool                   A_SaveState(struct SDL_RWops *stream, uint32_t uid);

/* ---------------------------------------------------------------------------
 * Deserialize the animation context that was previously written by A_SaveState.
 * ---------------------------------------------------------------------------
 */
bool                   A_LoadState(struct SDL_RWops *stream, uint32_t uid);

/* ---------------------------------------------------------------------------
 * Reads past an animation context written by A_SaveState, for an entity that
 * is gone.
 * ---------------------------------------------------------------------------
 */
bool                   A_SkipState(struct SDL_RWops *stream);

/* ---------------------------------------------------------------------------
 * Hashes the animation contexts for the determinism checks
 * (G_Det_RegisterModule). The move markers are the saving session's alone
 * and are left out.
 * ---------------------------------------------------------------------------
 */
uint64_t               A_DetHash(const char *dump);

/* ---------------------------------------------------------------------------
 * Initialize/teardown animation subsystem.
 * ---------------------------------------------------------------------------
 */
bool                   A_Init(void);
void                   A_Shutdown(void);
void                   A_ClearState(void);

/* ---------------------------------------------------------------------------
 * Add or remove an entity to the animation simulation.
 * ---------------------------------------------------------------------------
 */
bool                   A_AddEntity(uint32_t uid);
void                   A_RemoveEntity(uint32_t uid);

/* ---------------------------------------------------------------------------
 * Should be called once per simulation tick, at its start. Steps every
 * animation context to the tick.
 * ---------------------------------------------------------------------------
 */
void                   A_Tick(void);

/* ---------------------------------------------------------------------------
 * Whether the last tick stepped the entity's clip onto 'frame'.
 * ---------------------------------------------------------------------------
 */
bool                   A_FramePassed(uint32_t uid, int frame);

/*###########################################################################*/
/* ANIM ASSET LOADING                                                        */
/*###########################################################################*/

/* ---------------------------------------------------------------------------
 * Returns the size (in bytes) that is required to store private animation 
 * context for a single entity.
 * ---------------------------------------------------------------------------
 */
size_t A_AL_CtxBuffSize(void);

/* ---------------------------------------------------------------------------
 * Consumes lines of the stream and uses them to populate the private data, 
 * which is then returned in a malloc'd buffer.
 * ---------------------------------------------------------------------------
 */
void  *A_AL_PrivFromStream(const char *pfobj, const struct pfobj_hdr *header, SDL_RWops *stream);

/* ---------------------------------------------------------------------------
 * Rebuilds the private animation data from a cached blob: the contiguous buffer
 * is copied verbatim, its run-local pointers re-based, and the pose texture
 * re-appended, skipping the stream parse entirely.
 * ---------------------------------------------------------------------------
 */
void  *A_AL_PrivFromCache(const char *pfobj, const struct pfobj_cache *cache);

/* ---------------------------------------------------------------------------
 * Returns the size (in bytes) of the animation data buffer for a model header.
 * ---------------------------------------------------------------------------
 */
size_t A_AL_DataBuffSize(const struct pfobj_hdr *header);

/* ---------------------------------------------------------------------------
 * Dumps private animation data in PF Object format.
 * ---------------------------------------------------------------------------
 */
void   A_AL_DumpPrivate(FILE *stream, void *priv_data);

#endif
