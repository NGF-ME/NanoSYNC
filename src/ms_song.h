/* ms_song.h — one audio file's metadata (the Song of tools/ipod_import.py). */
#ifndef MS_SONG_H
#define MS_SONG_H
#include <stdint.h>
#include <stdbool.h>

typedef enum { MS_KIND_NONE, MS_KIND_MP3, MS_KIND_AAC, MS_KIND_ALAC, MS_KIND_WAV, MS_KIND_AIFF } ms_kind_t;

typedef struct {
    char *title, *artist, *album, *album_artist, *genre, *composer, *comment;
    char *sort_title, *sort_artist, *sort_album, *sort_album_artist;
    int track_number, track_count, disc_number, disc_count, year;
    bool compilation;
    double duration_ms;
    int bitrate;            /* kbps */
    int sample_rate;
    int channels;
    uint32_t size;          /* file size */
    ms_kind_t kind;
    const char *ext;        /* extension used on the iPod: ".mp3" ".m4a" ".wav" ".aif" */
    /* MP3: the duration is exact only with a Xing/VBRI header; otherwise the
       frames are counted while the file is copied (ms_mp3_scan_*) */
    bool mp3_estimated;
    uint32_t mp3_audio_start;   /* first byte after the ID3v2 tag */
    bool need_id3v1;            /* no ID3v2 title: read the ID3v1 tag at the end */
    bool title_from_name;       /* title is the file name (no tag had one) */
} ms_song_t;

void ms_song_free(ms_song_t *s);       /* frees the strings, not s */

/* Parse a file. Returns true with *s filled when the file is a format the iPod
   plays; false with `why` set (a short Chinese reason) otherwise. */
bool ms_song_read(const char *path, ms_song_t *s, char *why, int why_cap);

/* Is this file name an audio file at all (supported or not)? Non-audio files
   in /Music are ignored. 1 = a format we can sync, 0 = audio we cannot, -1 = not audio. */
int ms_song_ext_class(const char *name);

/* Frame counter fed with the whole MP3 file while it is copied. */
typedef struct {
    uint32_t skip;          /* bytes before the first frame (ID3v2) */
    uint64_t pos;
    uint8_t hdr[4];
    int hdr_have;
    uint32_t frame_left;    /* bytes of the current frame still to skip */
    uint32_t frames;
    uint64_t samples;
    uint64_t audio_bytes;
    int sample_rate;
    uint8_t tail[128];      /* last 128 bytes of the file (ID3v1) */
    uint32_t tail_have;
    bool lost;              /* sync lost: stop counting */
} ms_mp3_scan_t;
void ms_mp3_scan_init(ms_mp3_scan_t *m, uint32_t audio_start);
void ms_mp3_scan_feed(ms_mp3_scan_t *m, const uint8_t *p, uint32_t n);
/* apply the counted duration / bitrate / ID3v1 to the song */
void ms_mp3_scan_finish(ms_mp3_scan_t *m, ms_song_t *s);

#endif
