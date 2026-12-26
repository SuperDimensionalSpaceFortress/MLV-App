/*
 * Copyright (C) 2018 Bouncyball
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * as published by the Free Software Foundation; either version 2
 * of the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the
 * Free Software Foundation, Inc.,
 * 51 Franklin Street, Fifth Floor,
 * Boston, MA  02110-1301, USA.
 */

#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "darkframe.h"

#define MIN(a,b) (((a)<(b))?(a):(b))
#define MAX(a,b) (((a)>(b))?(a):(b))
#define COERCE(x,lo,hi) MAX(MIN((x),(hi)),(lo))

static uint64_t file_set_pos(FILE *stream, uint64_t offset, int whence)
{
#if defined(__WIN32)
    return fseeko64(stream, offset, whence);
#else
    return fseek(stream, offset, whence);
#endif
}

static uint32_t df_next_version(uint32_t current_version)
{
    current_version++;
    return current_version ? current_version : 1u;
}

static void df_bump_version(mlvObject_t * video)
{
    if (!video || !video->llrawproc) return;
    video->llrawproc->dark_frame_version = df_next_version(video->llrawproc->dark_frame_version);
}

static void df_free_copy(dark_frame_copy_t * copy)
{
    free(copy->data);
    free(copy->filename);
    memset(copy, 0, sizeof(*copy));
}

/* buffers of a loaded dark frame; filename is NULL for the internal one. Returns 0 only when everything is allocated */
static int df_alloc_copy(dark_frame_copy_t * copy, uint32_t size, const char * filename)
{
    copy->size = size;
    copy->data = calloc(size + 4, 1);
    if (filename) copy->filename = calloc(strlen(filename) + 1, 1);
    if (!copy->data || (filename && !copy->filename))
    {
        df_free_copy(copy);
        return 1;
    }
    if (filename) memcpy(copy->filename, filename, strlen(filename));
    return 0;
}

/* make a loaded dark frame the active one; the buffers move and copy is left empty */
static void df_install(mlvObject_t * video, dark_frame_copy_t * copy)
{
    df_free(video);
    video->llrawproc->dark_frame_hdr = copy->hdr;
    video->llrawproc->dark_frame_size = copy->size;
    video->llrawproc->dark_frame_data = copy->data;
    video->llrawproc->dark_frame_loaded_mode = copy->mode;
    video->llrawproc->dark_frame_loaded_filename = copy->filename;
    memset(copy, 0, sizeof(*copy));
    video->llrawproc->dark_frame_load_failed = 0;
    df_bump_version(video);
}

/* the active data is the external dark frame of the configured file */
static int df_active_is_configured_file(const llrawprocObject_t * llrawproc)
{
    return llrawproc->dark_frame_data
        && llrawproc->dark_frame_size != 0
        && llrawproc->dark_frame_loaded_mode == DF_EXT
        && llrawproc->dark_frame_filename
        && llrawproc->dark_frame_loaded_filename
        && strcmp(llrawproc->dark_frame_filename, llrawproc->dark_frame_loaded_filename) == 0;
}

static int df_loaded_matches_request(const mlvObject_t * video)
{
    if (!video || !video->llrawproc) return 0;

    const llrawprocObject_t * llrawproc = video->llrawproc;
    if (!llrawproc->dark_frame_data || llrawproc->dark_frame_size == 0) return 0;

    switch (llrawproc->dark_frame)
    {
        case DF_EXT:
            return df_active_is_configured_file(llrawproc);
        case DF_INT:
            return llrawproc->dark_frame_loaded_mode == DF_INT;
        default:
            return 0;
    }
}

int df_standby_matches(const mlvObject_t * video, const char * df_filename)
{
    const dark_frame_copy_t * standby = &video->llrawproc->dark_frame_standby;
    return standby->data && df_filename && strcmp(standby->filename, df_filename) == 0;
}

void df_free_standby(mlvObject_t * video)
{
    df_free_copy(&video->llrawproc->dark_frame_standby);
}

/* unload the darkframe mlv */
static void df_unload( mlvObject_t* df_mlv )
{
    /* Close all MLV file chunks */
    FILE** files = df_mlv->file;
    int entries = df_mlv->filenum;
    for(int i = 0; i < entries; i++)
        if(files[i]) fclose(files[i]);
    if(files) free(files);

    /* Free all memory */
    if(df_mlv->video_index) free(df_mlv->video_index);
    if(df_mlv->audio_index) free(df_mlv->audio_index);
    if(df_mlv->vers_index) free(df_mlv->vers_index);

    /* Free audio buffer */
    if(df_mlv->audio_data)
    {
        free(df_mlv->audio_data);
        df_mlv->audio_data = NULL;
    }

    /* Now free these */
    if(df_mlv->cached_frames)
    {
        free(df_mlv->cached_frames);
        df_mlv->cached_frames = NULL;
    }
    if(df_mlv->rgb_raw_frames) free(df_mlv->rgb_raw_frames);
    if(df_mlv->rgb_raw_current_frame) free(df_mlv->rgb_raw_current_frame);
    if(df_mlv->cache_memory_block) free(df_mlv->cache_memory_block);
    if(df_mlv->path) free(df_mlv->path);

    /* Mutex things here... */
    for (int i = 0; i < df_mlv->filenum; ++i)
        if(df_mlv->main_file_mutex) pthread_mutex_destroy(df_mlv->main_file_mutex + i);
    if(df_mlv->main_file_mutex) free(df_mlv->main_file_mutex);
    pthread_mutex_destroy(&df_mlv->g_mutexFind);
    pthread_mutex_destroy(&df_mlv->g_mutexCount);
    pthread_mutex_destroy(&df_mlv->g_mutexCacheLifecycle);
    pthread_mutex_destroy(&df_mlv->llrawproc_mutex);
    pthread_mutex_destroy(&df_mlv->llrawproc_worker_mutex);
}

/* the packed samples of a width x height frame are not all there, or have no usable bit depth */
static int df_not_decodable(uint64_t packed_size, uint32_t width, uint32_t height, uint32_t bits_per_pixel)
{
    return bits_per_pixel == 0 || bits_per_pixel > 16 || width == 0 || height == 0
        || packed_size < (uint64_t)width * height * bits_per_pixel / 8;
}

/* load dark frame from external averaged MLV file into loaded, which must be empty; video->llrawproc is not touched */
static int df_load_ext(const mlvObject_t * video, char * df_filename, dark_frame_copy_t * loaded, char * error_message)
{
    /* If file name is not set return error */
    if(!df_filename) return 1;
    /* Parse dark frame MLV */
    mlvObject_t df_mlv = { 0 };
    pthread_mutex_init(&df_mlv.g_mutexFind, NULL);
    pthread_mutex_init(&df_mlv.g_mutexCount, NULL);
    pthread_mutex_init(&df_mlv.g_mutexCacheLifecycle, NULL);
    pthread_mutex_init(&df_mlv.llrawproc_mutex, NULL);
    pthread_mutex_init(&df_mlv.llrawproc_worker_mutex, NULL);
    char err_msg[256] = { 0 };
    int ret = openMlvClip(&df_mlv, df_filename, 2, err_msg);
    if(ret != 0)
    {
#ifndef STDOUT_SILENT
        printf("DF: %s\n", err_msg);
#endif
        if(error_message != NULL) strcpy(error_message, err_msg);
        df_unload(&df_mlv);
        return ret;
    }

    /* if lossless MLV return error */
    if(df_mlv.MLVI.videoClass & MLV_VIDEO_CLASS_FLAG_LJ92)
    {
        snprintf(err_msg, sizeof(err_msg), "Can not use lossless MLV as a dark frame:\n\n%s", df_filename);
#ifndef STDOUT_SILENT
        printf("DF: %s\n", err_msg);
#endif
        if(error_message != NULL) strcpy(error_message, err_msg);
        /* Close darkframe MLV */
        df_unload( &df_mlv );
        return 1;
    }
    /* if resolution mismatch detected */
    if( (df_mlv.RAWI.xRes != video->RAWI.xRes) || (df_mlv.RAWI.yRes != video->RAWI.yRes) )
    {
        snprintf(err_msg, sizeof(err_msg), "Video clip and dark frame resolutions have not matched:\n\n%s", df_filename);
#ifndef STDOUT_SILENT
        printf("DF: %s\n", err_msg);
#endif
        if(error_message != NULL) strcpy(error_message, err_msg);
        /* Close darkframe MLV */
        df_unload( &df_mlv );
        return 1;
    }
    /* if MLV has more than one frame just show the warning */
    if( df_mlv.MLVI.videoFrameCount > 1 )
    {
        snprintf(err_msg, sizeof(err_msg), "For proper use as a dark frame all frames of this MLV have to be averaged first:\n\n%s", df_filename);
#ifndef STDOUT_SILENT
        printf("DF: %s\n", err_msg);
#endif
        if(error_message != NULL) strcpy(error_message, err_msg);
    }

    /* Allocate dark frame data buffer */
    uint8_t * df_packed_buf = calloc(df_mlv.video_index[0].frame_size, 1);
    if(!df_packed_buf || df_alloc_copy(loaded, df_mlv.RAWI.xRes * df_mlv.RAWI.yRes * 2, df_filename) != 0)
    {
        snprintf(err_msg, sizeof(err_msg), "Dark frame buffer allocation error");
#ifndef STDOUT_SILENT
        printf("DF: %s\n", err_msg);
#endif
        if(error_message != NULL) strcpy(error_message, err_msg);
        free(df_packed_buf);
        /* Close darkframe MLV */
        df_unload( &df_mlv );
        return 1;
    }
    /* Load dark frame data to the allocated buffer */
    file_set_pos(df_mlv.file[0], df_mlv.video_index[0].frame_offset, SEEK_SET);
    if ( df_not_decodable(df_mlv.video_index[0].frame_size, df_mlv.RAWI.xRes, df_mlv.RAWI.yRes, df_mlv.RAWI.raw_info.bits_per_pixel)
      || fread(df_packed_buf, df_mlv.video_index[0].frame_size, 1, df_mlv.file[0]) != 1 )
    {
        snprintf(err_msg, sizeof(err_msg), "Could not read dark frame from the file:\n\n%s", df_filename);
#ifndef STDOUT_SILENT
        printf("DF: %s\n", err_msg);
#endif
        if(error_message != NULL) strcpy(error_message, err_msg);
        free(df_packed_buf);
        df_free_copy(loaded);
        /* Close darkframe MLV */
        df_unload( &df_mlv );
        return 1;
    }
    /* Fill DARK block header */
    memcpy(&loaded->hdr.blockType, "DARK", 4);
    loaded->hdr.blockSize = sizeof(mlv_dark_hdr_t) + df_mlv.video_index[0].frame_size;
    loaded->hdr.timestamp = 0xFFFFFFFFFFFFFFFF;
    loaded->hdr.samplesAveraged = MAX(df_mlv.VIDF.frameNumber + 1, df_mlv.MLVI.videoFrameCount);
    loaded->hdr.cameraModel = df_mlv.IDNT.cameraModel;
    loaded->hdr.xRes = df_mlv.RAWI.xRes;
    loaded->hdr.yRes = df_mlv.RAWI.yRes;
    loaded->hdr.rawWidth = df_mlv.RAWI.raw_info.width;
    loaded->hdr.rawHeight = df_mlv.RAWI.raw_info.height;
    loaded->hdr.bits_per_pixel = df_mlv.RAWI.raw_info.bits_per_pixel;
    loaded->hdr.black_level = df_mlv.RAWI.raw_info.black_level;
    loaded->hdr.white_level = df_mlv.RAWI.raw_info.white_level;
    loaded->hdr.sourceFpsNom = df_mlv.MLVI.sourceFpsNom;
    loaded->hdr.sourceFpsDenom = df_mlv.MLVI.sourceFpsDenom;
    loaded->hdr.isoMode = df_mlv.EXPO.isoMode;
    loaded->hdr.isoValue = df_mlv.EXPO.isoValue;
    loaded->hdr.isoAnalog = df_mlv.EXPO.isoAnalog;
    loaded->hdr.digitalGain = df_mlv.EXPO.digitalGain;
    loaded->hdr.shutterValue = df_mlv.EXPO.shutterValue;
    loaded->hdr.binning_x = df_mlv.RAWC.binning_x;
    loaded->hdr.skipping_x = df_mlv.RAWC.skipping_x;
    loaded->hdr.binning_y = df_mlv.RAWC.binning_y;
    loaded->hdr.skipping_y = df_mlv.RAWC.skipping_y;
    /* Unpack to the dark frame 16bit buffer */
    dng_unpack_image_bits(loaded->data, (uint16_t*)df_packed_buf, df_mlv.RAWI.xRes, df_mlv.RAWI.yRes, df_mlv.RAWI.raw_info.bits_per_pixel);
    loaded->mode = DF_EXT;
#ifndef STDOUT_SILENT
    printf("DF: initialized Ext mode\n");
#endif
    free(df_packed_buf);

    /* Close darkframe MLV */
    df_unload( &df_mlv );

    return 0;
}

/* load dark frame from current MLVs internal DARK block into loaded, which must be empty; video->llrawproc is not touched.
 * One of another size than the clip loads, and the subtraction skips it: unchanged (DARKFRAME-INT-SIZE-MISMATCH-SILENT-1) */
static int df_load_int(mlvObject_t * video, dark_frame_copy_t * loaded)
{
    /* if DARK block is not found return error */
    if(!video->DARK.blockType[0]) return 1;
    /* Allocate dark frame data buffer */
    size_t df_packed_size = video->DARK.blockSize - sizeof(mlv_dark_hdr_t);
    uint8_t * df_packed_buf = calloc(df_packed_size, 1);
    if(!df_packed_buf || df_alloc_copy(loaded, video->DARK.xRes * video->DARK.yRes * 2, NULL) != 0)
    {
#ifndef STDOUT_SILENT
        printf("DF: dark frame buffer allocation error\n");
#endif
        free(df_packed_buf);
        return 1;
    }
    /* Load dark frame data to the allocated buffer */
    file_set_pos(video->file[0], video->dark_frame_offset, SEEK_SET);
    if ( df_not_decodable(df_packed_size, video->DARK.xRes, video->DARK.yRes, video->DARK.bits_per_pixel)
      || fread(df_packed_buf, df_packed_size, 1, video->file[0]) != 1 )
    {
#ifndef STDOUT_SILENT
        printf("DF: could not read the internal dark frame\n");
#endif
        free(df_packed_buf);
        df_free_copy(loaded);
        return 1;
    }
    /* Copy DARK block header */
    memcpy(&loaded->hdr, &video->DARK, sizeof(mlv_dark_hdr_t));
    /* Unpack to the dark frame 16bit buffer */
    dng_unpack_image_bits(loaded->data, (uint16_t*)df_packed_buf, video->DARK.xRes, video->DARK.yRes, video->DARK.bits_per_pixel);
    loaded->mode = DF_INT;
#ifndef STDOUT_SILENT
    printf("DF: initialized Int mode\n");
#endif
    free(df_packed_buf);
    return 0;
}

/* copy filename of external dark frame MLV to llrawproc structure */
void df_init_filename(mlvObject_t * video, char * df_filename)
{
    size_t df_filename_size = strlen(df_filename);
    video->llrawproc->dark_frame_filename = calloc(df_filename_size + 1, 1);
    memcpy(video->llrawproc->dark_frame_filename, df_filename, df_filename_size);
}

/* delete filename of external dark frame MLV from llrawproc structure */
void df_free_filename(mlvObject_t * video)
{
    if(video->llrawproc->dark_frame_filename) free(video->llrawproc->dark_frame_filename);
    video->llrawproc->dark_frame_filename = NULL;
}

/* subtract dark frame from the current frame */
void df_subtract(mlvObject_t * video, uint16_t * raw_image_buff, size_t raw_image_size)
{
    if( !video->llrawproc->dark_frame_data || (raw_image_size != video->llrawproc->dark_frame_size) )
    {
#ifndef STDOUT_SILENT
    printf("DF: subtracting is impossible, invalid dark frame'\n\n");
#endif
        return;
    }
#ifndef STDOUT_SILENT
    printf("Subtracting dark frame...'\n\n");
#endif
    df_subtract_snapshot(video->llrawproc->dark_frame_data,
                         video->llrawproc->dark_frame_size,
                         video->llrawproc->dark_frame_hdr.black_level,
                         video->RAWI.raw_info.bits_per_pixel,
                         raw_image_buff,
                         raw_image_size);
}

void df_subtract_snapshot(const uint16_t * dark_frame_data,
                          uint32_t dark_frame_size,
                          uint32_t dark_frame_black_level,
                          uint32_t raw_bits_per_pixel,
                          uint16_t * raw_image_buff,
                          size_t raw_image_size)
{
    if( !dark_frame_data || (raw_image_size != dark_frame_size) )
    {
#ifndef STDOUT_SILENT
    printf("DF: subtracting is impossible, invalid dark frame'\n\n");
#endif
        return;
    }
#ifndef STDOUT_SILENT
    printf("Subtracting dark frame...'\n\n");
#endif
    uint16_t white_level = (1 << raw_bits_per_pixel) - 1;

    uint32_t pixel_count = raw_image_size / 2;
#pragma omp parallel for
    for(uint32_t i = 0; i < pixel_count; i++)
    {
        int32_t orig_val = raw_image_buff[i];
        int32_t dark_val = dark_frame_data[i];

        raw_image_buff[i] = COERCE( orig_val - dark_val + dark_frame_black_level, 0, white_level );
    }
}

/* validate external dark frame file. Takes llrawproc_mutex itself, only after the file is read. A valid file waits in
 * the standby slot until its name is set; the correction in use stays. */
int df_validate(mlvObject_t * video, char * df_filename, char * error_message)
{
    dark_frame_copy_t loaded = { 0 };
    int ret = df_load_ext(video, df_filename, &loaded, error_message);

    pthread_mutex_lock(&video->llrawproc_mutex);
    df_free_standby(video);
    if(ret == 0)
    {
        video->llrawproc->dark_frame_standby = loaded;
    }
    else
    {
        df_free_filename(video);
        df_free(video);
    }
    pthread_mutex_unlock(&video->llrawproc_mutex);

    return ret;
}

/* process DF modes: Off, Ext or Int, if Off just free all DF data. Returns a DF_INIT_* value; llrawproc_mutex is held.
 * A failure is logged once, until a load succeeds (df_install) or the dark frame is set again (llrawproc.c). */
int df_init(mlvObject_t * video)
{
    llrawprocObject_t * llrawproc = video->llrawproc;
    dark_frame_copy_t loaded = { 0 };
    int ret;

    switch(llrawproc->dark_frame)
    {
        case DF_EXT:
            if( !llrawproc->dark_frame_filename ) return DF_INIT_NOTHING;
            if( df_loaded_matches_request(video) ) return DF_INIT_LOADED;
            if( df_standby_matches(video, llrawproc->dark_frame_filename) )
            {
                df_install(video, &llrawproc->dark_frame_standby);
                return DF_INIT_LOADED;
            }
            ret = df_load_ext(video, llrawproc->dark_frame_filename, &loaded, NULL);
            break;
        case DF_INT:
            if( df_loaded_matches_request(video) ) return DF_INIT_LOADED;
            if( !video->DARK.blockType[0] ) return DF_INIT_NOTHING;
            ret = df_load_int(video, &loaded);
            break;
        default:
            df_park(video);
            return DF_INIT_NOTHING; // DF mode = Off
    }

    if( ret == 0 )
    {
        df_install(video, &loaded);
        return DF_INIT_LOADED;
    }

    if( !llrawproc->dark_frame_load_failed )
    {
        llrawproc->dark_frame_load_failed = 1;
        fprintf(stderr, "DF: the dark frame could not be loaded, frames are not corrected: %s\n",
                llrawproc->dark_frame == DF_EXT ? llrawproc->dark_frame_filename : "internal dark frame of the clip");
    }
    return DF_INIT_FAILED;
}

/* dark frame switched off: keep the configured file's data for the next time it is switched on, free all else. A copy
 * already in the slot is newer (a validation puts it there) and stays. */
void df_park(mlvObject_t * video)
{
    llrawprocObject_t * llrawproc = video->llrawproc;
    if( !llrawproc->dark_frame_standby.data && df_active_is_configured_file(llrawproc) )
    {
        dark_frame_copy_t * standby = &llrawproc->dark_frame_standby;
        standby->hdr = llrawproc->dark_frame_hdr;
        standby->size = llrawproc->dark_frame_size;
        standby->data = llrawproc->dark_frame_data;
        standby->mode = llrawproc->dark_frame_loaded_mode;
        standby->filename = llrawproc->dark_frame_loaded_filename;
        llrawproc->dark_frame_data = NULL;
        llrawproc->dark_frame_size = 0;
        memset(&llrawproc->dark_frame_hdr, 0, sizeof(mlv_dark_hdr_t));
        llrawproc->dark_frame_loaded_filename = NULL;
    }
    df_free(video);
}

/* free all data of the active dark frame */
void df_free(mlvObject_t * video)
{
    const int had_state = video->llrawproc->dark_frame_data
                       || video->llrawproc->dark_frame_loaded_filename
                       || video->llrawproc->dark_frame_loaded_mode != DF_OFF;

    if(video->llrawproc->dark_frame_data)
    {
#ifndef STDOUT_SILENT
        printf("DF: all data freed\n");
#endif
        free(video->llrawproc->dark_frame_data);
        video->llrawproc->dark_frame_data = NULL;
        video->llrawproc->dark_frame_size = 0;
        memset(&video->llrawproc->dark_frame_hdr, 0, sizeof(mlv_dark_hdr_t));
    }
    free(video->llrawproc->dark_frame_loaded_filename);
    video->llrawproc->dark_frame_loaded_filename = NULL;
    video->llrawproc->dark_frame_loaded_mode = DF_OFF;
    if (had_state) df_bump_version(video);
}
