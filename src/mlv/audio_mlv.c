#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <math.h>
#include <pthread.h>
#include <inttypes.h>

#include "audio_mlv.h"
#include "video_mlv.h"
#include "analysis_io.h"

#include "mcraw/mcraw.h"

/* Usefull macros */
#include "macros.h"

#define MIN(a,b) (((a)<(b))?(a):(b))

static int checked_audio_capacity(uint64_t current_size,
                                  uint64_t item_size,
                                  uint64_t remaining_items,
                                  uint64_t *capacity)
{
    if (remaining_items != 0u && item_size > UINT64_MAX / remaining_items) {
        return 0;
    }
    const uint64_t remaining_size = remaining_items * item_size;
    if (item_size > UINT64_MAX - current_size
        || remaining_size > UINT64_MAX - current_size - item_size) {
        return 0;
    }
    *capacity = current_size + item_size + remaining_size;
    return *capacity <= SIZE_MAX;
}

static const char * iXML =
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
    "<BWFXML>"
    "<IXML_VERSION>1.5</IXML_VERSION>"
    "<PROJECT>%s</PROJECT>"
    "<NOTE>%s</NOTE>"
    "<CIRCLED>FALSE</CIRCLED>"
    "<BLACKMAGIC-KEYWORDS>%s</BLACKMAGIC-KEYWORDS>"
    "<TAPE>%d</TAPE>"
    "<SCENE>%d</SCENE>"
    "<BLACKMAGIC-SHOT>%d</BLACKMAGIC-SHOT>"
    "<TAKE>%d</TAKE>"
    "<BLACKMAGIC-ANGLE>ms</BLACKMAGIC-ANGLE>"
    "<SPEED>"
    "<MASTER_SPEED>%d/%d</MASTER_SPEED>"
    "<CURRENT_SPEED>%d/%d</CURRENT_SPEED>"
    "<TIMECODE_RATE>%d/%d</TIMECODE_RATE>"
    "<TIMECODE_FLAG>NDF</TIMECODE_FLAG>"
    "</SPEED>"
    "</BWFXML>";

#pragma pack(push,1)

typedef struct {
    char description[256];
    char originator[32];
    char originator_reference[32];
    char origination_date[10];      //yyyy:mm:dd
    char origination_time[8];       //hh:mm:ss
    uint64_t time_reference;
    uint16_t version;
    uint8_t umid[64];
    int16_t loudness_value;
    int16_t loudness_range;
    int16_t max_true_peak_level;
    int16_t max_momentary_loudness;
    int16_t max_short_term_loudness;
    uint8_t reserved[180];
    char coding_history[4];
} wave_bext_t;

typedef struct {
    //file header
    char RIFF[4];               // "RIFF"
    uint32_t file_size;
    char WAVE[4];               // "WAVE"
    //bext subchunk
    char bext_id[4];
    uint32_t bext_size;
    wave_bext_t bext;
    //iXML subchunk
    char iXML_id[4];
    uint32_t iXML_size;
    char iXML[1024];
    //subchunk1
    char fmt[4];                // "fmt"
    uint32_t subchunk1_size;    // 16
    uint16_t audio_format;      // 1 (PCM)
    uint16_t num_channels;
    uint32_t sample_rate;
    uint32_t byte_rate;
    uint16_t block_align;
    uint16_t bits_per_sample;
    //subchunk2
    char data[4];               // "data"
    uint32_t subchunk2_size;
    //audio data start
} wave_header_t;

#pragma pack(pop)

static uint64_t file_set_pos(FILE *stream, uint64_t offset, int whence)
{
    if (mlvAnalysisStopped()) return (uint64_t)-1;
#if defined(__WIN32)
    return fseeko64(stream, offset, whence);
#else
    return fseek(stream, offset, whence);
#endif
}

/* When allocating memory for audio use this */
static uint64_t initMlvAudioSize(mlvObject_t * video)
{
    uint64_t size = 0;
    for (uint32_t i = 0; i < video->audios; ++i)
    {
        size += video->audio_index[i].frame_size;
    }
    return size;
}

/* Validate WAVI header before any division/modulo so malformed MLVs (bitsPerSample==0, channels==0,
 * samplingRate==0, non-PCM format, etc.) cleanly disable audio without crashing clip open or export. */
static int mlv_audio_header_usable(const mlvObject_t *video, uint64_t *sample_size_out, uint64_t *block_align_out)
{
    if (!video || !doesMlvHaveAudio(video)) return 0;
    if (video->WAVI.format != 1) return 0; /* 1 = WAVE_FORMAT_PCM (linear PCM) */
    const uint16_t channels = getMlvAudioChannels(video);
    const uint16_t bits = getMlvAudioBitsPerSample(video);
    const uint32_t rate = getMlvSampleRate(video);
    if (channels < 1 || channels > 8) return 0;
    if (bits != 8 && bits != 16 && bits != 24 && bits != 32) return 0;
    if (rate < 8000 || rate > 384000) return 0;
    const uint64_t sample_size = (uint64_t)channels * (uint64_t)(bits / 8);
    const uint64_t block_align = sample_size * 1024ULL;
    if (sample_size == 0 || block_align == 0) return 0;
    if (sample_size_out) *sample_size_out = sample_size;
    if (block_align_out) *block_align_out = block_align;
    return 1;
}

int computeMlvTrimAudioSlice(const mlvObject_t * video,
                             uint32_t frame_start,
                             uint32_t frame_end,
                             uint64_t * start_offset_out,
                             uint64_t * write_size_out)
{
    uint64_t audio_sample_size = 0;
    uint64_t block_align = 0;
    if (!mlv_audio_header_usable(video, &audio_sample_size, &block_align)) return 0;
    if (!video->audio_data || video->audio_size == 0) return 0;
    if (frame_start < 1 || frame_end < frame_start) return 0;

    const double fps = (double)getMlvFramerate(video);
    if (!(fps > 0.0) || !isfinite(fps)) return 0;

    const double start_raw = ((double)getMlvSampleRate(video) * (double)audio_sample_size * (double)(frame_start - 1)) / fps;
    if (!isfinite(start_raw) || start_raw < 0.0 || start_raw >= (double)video->audio_size) return 0;
    uint64_t start_offset = (uint64_t)start_raw;
    start_offset -= (start_offset % audio_sample_size);
    if (start_offset >= video->audio_size) return 0;

    /* Always cap write length against REMAINING bytes from start_offset, never total audio_size */
    const uint64_t remaining = video->audio_size - start_offset;
    const double cut_raw = ((double)getMlvSampleRate(video) * (double)audio_sample_size * (double)(frame_end - frame_start + 1)) / fps;
    if (!isfinite(cut_raw) || !(cut_raw > 0.0)) return 0;

    uint64_t write_size = remaining;
    if (cut_raw < (double)remaining)
    {
        const uint64_t cut_size = (uint64_t)cut_raw;
        const uint64_t aligned = (cut_size <= UINT64_MAX - block_align)
            ? (cut_size - (cut_size % block_align) + block_align)
            : remaining;
        write_size = MIN(aligned, remaining);
    }

    const uint64_t max_payload = (uint64_t)UINT32_MAX - (uint64_t)sizeof(mlv_audf_hdr_t);
    const uint64_t max_audio_size = max_payload - (max_payload % block_align);
    if (write_size > max_audio_size) write_size = max_audio_size;
    if (write_size == 0) return 0;

    if (start_offset_out) *start_offset_out = start_offset;
    if (write_size_out) *write_size_out = write_size;
    return 1;
}

/* Generate the header for the audio wave file */
static wave_header_t generateMlvAudioToWaveHeader(mlvObject_t * video, uint64_t wave_data_size, uint32_t frame_offset)
{
    uint64_t file_size = wave_data_size + sizeof(wave_header_t);
    /* time reference is the audio sample count from recording start */
    double orig_fps = (video->MLVI.sourceFpsDenom != 0) ? (double)getMlvFramerateOrig(video) : 0.0;
    uint64_t time_reference = 0ULL;
    if (orig_fps > 0.0 && isfinite(orig_fps) && video->video_index != NULL)
    {
        const double raw_ref = (((double)video->video_index[0].frame_number + (double)frame_offset)
                              * (double)getMlvSampleRate(video)) / orig_fps;
        if (isfinite(raw_ref) && raw_ref >= 0.0 && raw_ref < 9007199254740992.0)
            time_reference = (uint64_t)raw_ref;
    }

    wave_header_t wave_header = {
        .RIFF                = {'R','I','F','F'},
        .file_size           = file_size - 8,
        .WAVE                = {'W','A','V','E'},
        .bext_id             = {'b','e','x','t'},
        .bext_size           = sizeof( wave_bext_t ),
        .bext.time_reference = time_reference,
        .bext.version        = 0x1,
        .bext.coding_history = {'P','C','M',' '},
        .iXML_id             = {'i','X','M','L'},
        .iXML_size           = 1024,
        .fmt                 = {'f','m','t',' '},
        .subchunk1_size      = 16,
        .audio_format        = 1,
        .num_channels        = getMlvAudioChannels(video),
        .sample_rate         = getMlvSampleRate(video),
        .byte_rate           = (getMlvSampleRate(video) * getMlvAudioChannels(video) * getMlvAudioBitsPerSample(video)) / 8,
        .block_align         = (getMlvAudioChannels(video) * getMlvAudioBitsPerSample(video)) / 8,
        .bits_per_sample     = 16,
        .data                = {'d','a','t','a'},
        .subchunk2_size      = wave_data_size
    };

    char temp[33] = { 0 };
    snprintf(temp, sizeof(temp), "Exported MLV Audio");
    memcpy(wave_header.bext.description, temp, 32);
    snprintf(temp, sizeof(temp), "%s", getMlvCamera(video));
    memcpy(wave_header.bext.originator, temp, 32);
    snprintf(temp, sizeof(temp), "JPCAN%04d%.8s%02d%02d%02d%09d", getMlvCameraModel(video), getMlvCameraSerial(video), getMlvTmHour(video), getMlvTmMin(video), getMlvTmSec(video), rand());
    memcpy(wave_header.bext.originator_reference, temp, 32);
    snprintf(temp, sizeof(temp), "%04d:%02d:%02d", getMlvTmYear(video), getMlvTmMonth(video), getMlvTmDay(video));
    memcpy(wave_header.bext.origination_date, temp, 10);
    snprintf(temp, sizeof(temp), "%02d:%02d:%02d", getMlvTmHour(video), getMlvTmMin(video), getMlvTmSec(video));
    memcpy(wave_header.bext.origination_time, temp, 8);

    char * project = "MLV App";
    char * notes = "";
    char * keywords = "";
    int tape = 1, scene = 1, shot = 1, take = 1;
    int fps_denom = video->MLVI.sourceFpsDenom;
    int fps_nom = video->MLVI.sourceFpsNom;
    snprintf(wave_header.iXML, wave_header.iXML_size, iXML, project, notes, keywords, tape, scene, shot, take, fps_nom, fps_denom, fps_nom, fps_denom, fps_nom, fps_denom);

    return wave_header;
}

/* Writes the MLV's audio in WAVE format to a given file path, between the frames cut_in & cut_out (1<=..<=getMlvFrames) */
void writeMlvAudioToWaveCut(mlvObject_t * video, char * path, uint32_t cut_in, uint32_t cut_out)
{
    uint64_t audio_sample_size = 0;
    uint64_t block_align = 0;
    if (!mlv_audio_header_usable(video, &audio_sample_size, &block_align)) return;
    if (!video->audio_data || video->audio_size == 0) return;
    if (cut_in < 1 || cut_out < cut_in || cut_out > getMlvFrames(video)) return;

    const uint64_t frames = (uint64_t)(cut_out - cut_in) + 1ULL;

    double orig_fps = (video->MLVI.sourceFpsDenom != 0) ? (double)getMlvFramerateOrig(video) : 0.0;
    double cur_fps = (double)getMlvFramerate(video);
    if (!(orig_fps > 0.0) || !isfinite(orig_fps) || !(cur_fps > 0.0) || !isfinite(cur_fps)) return;

    /* Calculate cut_in offset safely before casting float -> uint64_t */
    const double start_raw = ((double)getMlvSampleRate(video) * (double)audio_sample_size * (double)(cut_in - 1)) / orig_fps;
    if (!isfinite(start_raw) || start_raw < 0.0 || start_raw >= (double)video->audio_size) return;
    const uint64_t in_offset = (uint64_t)start_raw;
    /* Make sure in offset value is multiple of sum of all channel sample sizes */
    const uint64_t in_offset_aligned = in_offset - (in_offset % audio_sample_size);
    if (in_offset_aligned >= video->audio_size) return;

    /* Calculate cut audio size clamped strictly against remaining bytes before casting float -> uint64_t */
    const uint64_t remaining = video->audio_size - in_offset_aligned;
    const double len_raw = ((double)getMlvSampleRate(video) * (double)audio_sample_size * (double)frames) / cur_fps;
    if (!isfinite(len_raw) || !(len_raw > 0.0)) return;
    uint64_t wave_data_size = remaining;
    if (len_raw < (double)remaining)
    {
        const uint64_t cut_audio_size = (uint64_t)len_raw;
        const uint64_t cut_audio_size_aligned = (cut_audio_size <= UINT64_MAX - block_align)
            ? (cut_audio_size - (cut_audio_size % block_align) + block_align)
            : remaining;
        wave_data_size = MIN(cut_audio_size_aligned, remaining);
    }
    if (wave_data_size == 0) return;
    /* Get wav header */
    wave_header_t wave_header = generateMlvAudioToWaveHeader(video, wave_data_size, cut_in - 1);

    FILE * wave_file = fopen(path, "wb");
    if( !wave_file ) return;
    /* Write header */
    fwrite(&wave_header, sizeof(wave_header_t), 1, wave_file);
    /* Write data, shift buffer by in_offset_aligned */
    fwrite(video->audio_data + in_offset_aligned, (size_t)wave_data_size, 1, wave_file);

    fclose(wave_file);
}

/* Writes the MLV's audio in WAVE format to a given file path */
void writeMlvAudioToWave(mlvObject_t * video, char * path)
{
    if (!mlv_audio_header_usable(video, NULL, NULL)) return;
    if (!video->audio_data || video->audio_size == 0) return;

    /* Get wav header */
    wave_header_t wave_header = generateMlvAudioToWaveHeader(video, video->audio_size, 0);

    FILE * wave_file = fopen(path, "wb");
    if( !wave_file ) return;
    /* Write header */
    fwrite(&wave_header, sizeof(wave_header_t), 1, wave_file);
    /* Write data */
    fwrite(video->audio_data, video->audio_size, 1, wave_file);

    fclose(wave_file);
}

/* The last index entry that is not later than `time`; the first entry when all are later. */
static uint32_t mlv_audio_entry_at(const mlvObject_t * video, uint64_t time)
{
    uint32_t low = 0;
    uint32_t high = video->frames;
    while (high - low > 1u)
    {
        const uint32_t middle = low + (high - low) / 2u;
        if (video->video_index[middle].frame_time <= time) low = middle; else high = middle;
    }
    return low;
}

/* Several entries can share one time. *first and *last are the first and the last frame that is still there among the entries
 * with the time of `entry`; placeholders of lost frames count only when there are no others. 1 = both kinds share the time. */
static int mlv_audio_frames_at(const mlvObject_t * video, uint32_t entry, uint32_t * first, uint32_t * last)
{
    const frame_index_t * frames = video->video_index;
    uint32_t from = entry;
    uint32_t to = entry;
    while (from > 0 && frames[from - 1u].frame_time == frames[entry].frame_time) --from;
    while (to + 1u < video->frames && frames[to + 1u].frame_time == frames[entry].frame_time) ++to;
    uint32_t there = 0;
    *first = from;
    *last = to;
    for (uint32_t f = from; f <= to; ++f)
    {
        if (frames[f].frame_type == MLV_WALK_PLACEHOLDER) continue;
        if (!there++) *first = f;
        *last = f;
    }
    return there > 0 && there <= to - from;
}

/* The sample at which `time` belongs, counted from the first entry. Playback, the size limit and the export cut count frames
 * at the nominal rate, so a time between two frames gets the place between their places, however uneven the times are. */
static double mlv_audio_nominal_sample(const mlvObject_t * video, uint64_t time)
{
    const frame_index_t * frames = video->video_index;
    const double rate = (double)getMlvSampleRate(video);
    const double fps = getMlvFramerateOrig(video);
    const uint32_t entry = mlv_audio_entry_at(video, time);
    uint32_t first = 0;
    uint32_t last = 0;
    if (time <= frames[0].frame_time)
    {
        mlv_audio_frames_at(video, 0, &first, &last);
        return (double)first * rate / fps - (double)(frames[0].frame_time - time) * rate / 1000000.0;
    }
    mlv_audio_frames_at(video, entry, &first, &last);
    const uint32_t place = last;
    const double since = (double)(time - frames[entry].frame_time);
    if (entry + 1u == video->frames) return ((double)place + MIN(since * fps / 1000000.0, (double)(video->frames - place))) * rate / fps;
    mlv_audio_frames_at(video, entry + 1u, &first, &last);
    const double part = since / (double)(frames[entry + 1u].frame_time - frames[entry].frame_time);
    return ((double)place + part * (double)(first - place)) * rate / fps;
}

/* 1 when an empty companion file lies between the files `one` and `other`, in either order: frames need not be in order on disk. */
static int mlv_audio_empty_file_between(const mlvObject_t * video, uint32_t one, uint32_t other)
{
    const uint32_t after = one < other ? other : one;
    for (uint32_t file = MIN(one, other) + 1u; file < after && file < 128u; ++file)
    {
        if ((video->index_empty_chunk_bits[file / 64u] >> (file % 64u)) & 1u) return 1;
    }
    return 0;
}

/* Where the first audio block starts: `positive` bytes after the first video frame, or `negative` bytes before it. By the two
 * times; by frames, like the silence, when an empty file lies before the block, or when the block has exactly the time that a
 * frame shares with a placeholder: the times do not tell the two apart. 0 = further away than any buffer holds. */
static int mlv_audio_sync_offsets(const mlvObject_t * video, uint64_t audio_sample_size, uint64_t * negative, uint64_t * positive)
{
    double raw_sync = ( (double)video->video_index[0].frame_time - (double)video->audio_index[0].frame_time )
                    * ( (double)getMlvSampleRate(video) * (double)audio_sample_size / 1000000.0 );
    const uint32_t entry = mlv_audio_entry_at(video, video->audio_index[0].frame_time);
    uint32_t first = 0;
    uint32_t last = 0;
    if (video->index_empty_chunks > 0
        && (mlv_audio_empty_file_between(video, 0, video->audio_index[0].chunk_num)
            || (video->video_index[entry].frame_time == video->audio_index[0].frame_time
                && mlv_audio_frames_at(video, entry, &first, &last))))
    {
        raw_sync = -floor(mlv_audio_nominal_sample(video, video->audio_index[0].frame_time) + 0.5) * (double)audio_sample_size;
    }
    /* Bound magnitude strictly below 2^53 (exact in IEEE-754 double, well below INT64_MAX and 64-bit SIZE_MAX)
     * and below SIZE_MAX before converting to unsigned uint64_t so +/-2^63 can never invoke UB or INT64_MIN negation. */
    const double max_sync_mag = 9007199254740992.0; /* 2^53 */
    const double raw_mag = fabs(raw_sync);
    if (!isfinite(raw_sync) || raw_mag >= max_sync_mag || raw_mag >= (double)SIZE_MAX) return 0;
    const uint64_t sync_mag = (uint64_t)raw_mag;
    const uint64_t aligned_mag = sync_mag - (sync_mag % audio_sample_size);
    *negative = raw_sync >= 0.0 ? aligned_mag : 0;
    *positive = raw_sync >= 0.0 ? 0 : aligned_mag;
    return 1;
}

/* The bytes of silence that belong before audio block i when `placed` bytes lie before it: the sound that a skipped empty
 * companion file took, or 0. Without it all later sound would play too early. UINT64_MAX = more than any buffer holds. */
static uint64_t mlv_audio_silence_before(const mlvObject_t * video, uint32_t i, uint64_t audio_sample_size, uint64_t placed)
{
    if (i == 0 || !mlv_audio_empty_file_between(video, video->audio_index[i - 1u].chunk_num, video->audio_index[i].chunk_num)) return 0;
    uint64_t negative = 0;
    uint64_t positive = 0;
    if (!mlv_audio_sync_offsets(video, audio_sample_size, &negative, &positive)) return UINT64_MAX;
    const double samples = mlv_audio_nominal_sample(video, video->audio_index[i].frame_time);
    if (!(samples > 0.0)) return 0;
    if (samples >= 9007199254740992.0 / (double)audio_sample_size) return UINT64_MAX;   /* 2^53: exact in a double */
    const uint64_t place = (uint64_t)(samples + 0.5) * audio_sample_size + negative;   /* counted from the first block */
    return place > positive && place - positive > placed ? place - positive - placed : 0;
}

void readMlvAudioData(mlvObject_t * video)
{
    if (!video) return;
    uint64_t audio_sample_size = 0;
    uint64_t block_align = 0;
    if (!mlv_audio_header_usable(video, &audio_sample_size, &block_align)
     || !video->audio_index || !video->video_index || video->frames == 0
     || video->MLVI.sourceFpsDenom == 0 || video->MLVI.sourceFpsNom == 0)
    {
        video->audio_data = NULL;
        video->audio_size = 0;
        video->audio_buffer_size = 0;
        return;
    }

    int fread_err = 1;
    uint64_t mlv_audio_buffer_offset = 0;
    uint64_t allocated_size = initMlvAudioSize(video);
    const int silence_byte = getMlvAudioBitsPerSample(video) == 8 ? 0x80 : 0;   /* 8 bit PCM is unsigned */
    if (video->index_empty_chunks > 0)
    {
        allocated_size = 0;
        for (uint32_t i = 0; i < video->audios; ++i)
        {
            const uint64_t silence = mlv_audio_silence_before(video, i, audio_sample_size, allocated_size);
            const uint64_t block_size = video->audio_index[i].frame_size;
            if (silence >= SIZE_MAX - allocated_size || block_size > SIZE_MAX - allocated_size - silence)
            {
                video->audio_data = NULL;
                video->audio_size = 0;
                video->audio_buffer_size = 0;
                return;
            }
            allocated_size += silence + block_size;
        }
    }
    if (allocated_size > SIZE_MAX) return;
    uint8_t * mlv_audio_buffer = allocated_size ? malloc(allocated_size) : NULL;
    uint64_t mlv_audio_size = allocated_size;

    if (mlv_audio_size && !mlv_audio_buffer)
    {
#ifndef STDOUT_SILENT
    printf("Audio frame buffer allocation error");
#endif
        return;
    }

    if (isMcrawLoaded(video))
    {
        mr_item_t hdr_item = {};

        mlv_audio_size = 0;

        for (uint32_t i = 0; i < video->audios; ++i)
        {
            if (mlvAnalysisStopped()) { fread_err = 0; break; }
            pthread_mutex_lock(video->main_file_mutex + video->audio_index[i].chunk_num);

            /* Go to audio block position */
            file_set_pos(video->file[0], video->audio_index[i].block_offset, SEEK_SET);

            /* Read data header */
            const size_t header_read = mlvAnalysisRead(&hdr_item, sizeof(mr_item_t), 1, video->file[0]);
            fread_err &= header_read;
            if (header_read != 1u) {
                pthread_mutex_unlock(video->main_file_mutex + video->audio_index[i].chunk_num);
                free(mlv_audio_buffer);
                return;
            }

            if (hdr_item.size > UINT64_MAX - mlv_audio_size)
            {
                pthread_mutex_unlock(video->main_file_mutex + video->audio_index[i].chunk_num);
                free(mlv_audio_buffer);
                return;
            }

            if (mlv_audio_size + hdr_item.size > allocated_size)
            {
                uint64_t required_size = 0;
                if (!checked_audio_capacity(mlv_audio_size,
                                            hdr_item.size,
                                            (uint64_t)(video->audios - i),
                                            &required_size)) {
                    pthread_mutex_unlock(video->main_file_mutex + video->audio_index[i].chunk_num);
                    free(mlv_audio_buffer);
                    return;
                }
                uint8_t *resized = realloc(mlv_audio_buffer, (size_t)required_size);
                if (!resized) {
                    pthread_mutex_unlock(video->main_file_mutex + video->audio_index[i].chunk_num);
                    free(mlv_audio_buffer);
                    return;
                }
                mlv_audio_buffer = resized;
                allocated_size = required_size;
            }

            /* Read to location of audio */
            fread_err &= mlvAnalysisRead(mlv_audio_buffer + mlv_audio_size, hdr_item.size, 1, video->file[0]);

            if (i == 0)
            {
                mr_audio_metadata_t metadata = {};
                if (mlvAnalysisRead(&metadata, sizeof(mr_audio_metadata_t), 1, video->file[0]) == 1)
                {
                    if (metadata.item.type == AUDIO_DATA_METADATA) {
                        video->audio_index[i].frame_time = metadata.timestampNs / 1000000;
                    }
                }
            }

            pthread_mutex_unlock(video->main_file_mutex + video->audio_index[i].chunk_num);

            /* New audio position */
            mlv_audio_size += hdr_item.size;
        }

        if (video->audio_index[0].frame_time == 0) {
            video->audio_index[0].frame_time = video->video_index[0].frame_time;
        }
    }
    else
    {
        for (uint32_t i = 0; i < video->audios; ++i)
        {
            if (mlvAnalysisStopped()) { fread_err = 0; break; }
            const uint64_t silence = mlv_audio_buffer
                ? mlv_audio_silence_before(video, i, audio_sample_size, mlv_audio_buffer_offset) : 0;
            if (silence) memset(mlv_audio_buffer + mlv_audio_buffer_offset, silence_byte, (size_t)silence);
            mlv_audio_buffer_offset += silence;
            pthread_mutex_lock(video->main_file_mutex + video->audio_index[i].chunk_num);
            /* Go to audio block position */
            file_set_pos(video->file[video->audio_index[i].chunk_num], video->audio_index[i].frame_offset, SEEK_SET);
            /* Read to location of audio */
            fread_err &= mlvAnalysisRead(mlv_audio_buffer + mlv_audio_buffer_offset, video->audio_index[i].frame_size, 1, video->file[video->audio_index[i].chunk_num]);
            pthread_mutex_unlock(video->main_file_mutex + video->audio_index[i].chunk_num);
            /* New audio position */
            mlv_audio_buffer_offset += video->audio_index[i].frame_size;
        }
    }

    if (!fread_err || !mlv_audio_buffer || mlv_audio_size == 0)
    {
#ifndef STDOUT_SILENT
        if (!fread_err) printf("Audio frame data read error");
#endif
        free(mlv_audio_buffer);
        video->audio_data = NULL;
        video->audio_size = 0;
        video->audio_buffer_size = 0;
        return;
    }

    /* Get time difference of first video and audio frames and calculate the sync offset */
    uint64_t negative_offset = 0;
    uint64_t positive_offset = 0;
    if (!mlv_audio_sync_offsets(video, audio_sample_size, &negative_offset, &positive_offset))
    {
        free(mlv_audio_buffer);
        video->audio_data = NULL;
        video->audio_size = 0;
        video->audio_buffer_size = 0;
        return;
    }

    if (negative_offset >= mlv_audio_size || positive_offset > (uint64_t)SIZE_MAX - mlv_audio_size)
    {
        free(mlv_audio_buffer);
        video->audio_data = NULL;
        video->audio_size = 0;
        video->audio_buffer_size = 0;
        return;
    }

    /* Calculate synced audio size */
    uint64_t synced_audio_size = (mlv_audio_size - negative_offset) + positive_offset;
    if (synced_audio_size > (uint64_t)SIZE_MAX - block_align)
    {
        free(mlv_audio_buffer);
        video->audio_data = NULL;
        video->audio_size = 0;
        video->audio_buffer_size = 0;
        return;
    }
    /* Check if synced_audio_size is multiple of 'block_align' bytes and add one more block */
    uint64_t synced_audio_size_aligned = synced_audio_size - (synced_audio_size % block_align) + block_align;

    /* Allocate synced audio buffer */
    video->audio_data = calloc( (size_t)synced_audio_size_aligned, 1 );
    if(!video->audio_data)
    {
#ifndef STDOUT_SILENT
        printf("Synced and aligned audio buffer allocation error");
#endif
        free(mlv_audio_buffer);
        video->audio_size = 0;
        video->audio_buffer_size = 0;
        return;
    }

    if (silence_byte && video->index_empty_chunks > 0)
    {
        /* The lead before the first block stays 0, as in a clip without an empty file, unless one lies before that block. */
        const uint64_t lead = mlv_audio_empty_file_between(video, 0, video->audio_index[0].chunk_num) ? 0 : positive_offset;
        memset(video->audio_data + lead, silence_byte, (size_t)(synced_audio_size_aligned - lead));
    }

    /* Copy cut/shifted audio data to the synced audio buffer */
    memcpy(video->audio_data + positive_offset, mlv_audio_buffer + negative_offset, (size_t)(mlv_audio_size - negative_offset));
    free(mlv_audio_buffer);

    /* Calculate theoretical audio size according to fps */
    double orig_fps = (double)getMlvFramerateOrig(video);
    uint64_t final_audio_size_aligned = synced_audio_size_aligned;
    if (orig_fps > 0.0 && isfinite(orig_fps))
    {
        const double raw_theoretic = ( (double)getMlvSampleRate(video) * (double)audio_sample_size * (double)getMlvFrames(video) ) / orig_fps;
        if (isfinite(raw_theoretic) && raw_theoretic >= 0.0 && raw_theoretic < (double)(UINT64_MAX - block_align))
        {
            uint64_t theoretic_size = (uint64_t)raw_theoretic;
            uint64_t theoretic_size_aligned = theoretic_size - (theoretic_size % block_align) + block_align;
            final_audio_size_aligned = MIN(theoretic_size_aligned, synced_audio_size_aligned);
        }
    }

    video->audio_buffer_size = synced_audio_size_aligned;
    video->audio_size = final_audio_size_aligned;

#ifndef STDOUT_SILENT
    printf("\nnegative_offset = %lu, positive_offset = %lu, synced_audio_size_aligned = %lu, final_audio_size_aligned = %lu\n", negative_offset, positive_offset, synced_audio_size_aligned, final_audio_size_aligned);
#endif
}
