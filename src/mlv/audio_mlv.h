#ifndef _audio_mlv_
#define _audio_mlv_

/* mlvObject_t */
#include "mlv_object.h"

/* Usefull macros */
#include "macros.h"

/* Writes cut MLV audio into Broacast Wave format */
void writeMlvAudioToWaveCut(mlvObject_t * video, char * path, uint32_t cut_in, uint32_t cut_out);
/* Writes MLV audio into Broacast Wave format */
void writeMlvAudioToWave(mlvObject_t * video, char * path);
/* Fills mlvObject_t fields, allocates audio buffer and sets audio size.
 * Returns 1 when the analysis budget ended the read: the clip then has no audio data, and nothing is known about it.
 * Returns 0 otherwise, with audio or without. */
int readMlvAudioData(mlvObject_t * video);
/* Compute bounded MLV trim/export AUDF slice [start_offset, start_offset + write_size) <= audio_size.
 * Returns 1 with valid offsets and non-zero write_size when exportable audio exists; 0 otherwise. */
int computeMlvTrimAudioSlice(const mlvObject_t * video,
                             uint32_t frame_start,
                             uint32_t frame_end,
                             uint64_t * start_offset_out,
                             uint64_t * write_size_out);

#endif
