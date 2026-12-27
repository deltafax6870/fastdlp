/* fastdlp - native GTK4 download + media conversion utility.
 * Download engine: bundled yt-dlp checkout (vendor/yt-dlp).
 * Conversion/verification: FFmpeg / ffprobe.
 * All subprocesses are launched with explicit argv via GSubprocess
 * (async, streaming pipes) so the GTK thread stays responsive.
 */
#include <gtk/gtk.h>
#include <glib.h>
#include <glib-object.h>
#include <glib/gstdio.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <malloc.h>
#include <gio/gio.h>
#include <gio/gunixinputstream.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/* Types                                                              */
/* ------------------------------------------------------------------ */
typedef enum {
    PRESET_ORIGINAL = 0,
    PRESET_MP4_H264,
    PRESET_MP4_HEVC,
    PRESET_MKV,
    PRESET_WEBM,
    PRESET_MP3,
    PRESET_AAC,
    PRESET_FLAC,
    PRESET_OPUS,
    PRESET_COPY,
    PRESET_CUSTOM,
    N_PRESETS
} Preset;

typedef enum { ACCEL_AUTO = 0, ACCEL_VAAPI, ACCEL_NVENC, ACCEL_CPU } Accel;

typedef enum {
    JOB_QUEUED = 0,
    JOB_DOWNLOADING,
    JOB_CONVERTING,
    JOB_VERIFYING,
    JOB_COMPLETED,
    JOB_FAILED,
    JOB_CANCELLED
} JobState;

typedef struct {
    Preset preset;
    char *muxer;   /* ffmpeg muxer name, "" = infer/default */
    char *venc;    /* video encoder name, "" = none, "copy" = stream copy */
    char *aenc;    /* audio encoder name, "" = none, "copy" = stream copy */
    Accel accel;
    char *outdir;
    char *ext;     /* preferred output extension hint (no dot), may be "" */
    gboolean audio_only;
    int max_height;         /* 0 = highest available; download limit only */
    int quality;            /* 0 very high, 1 high, 2 balanced */
    int video_kbps;         /* 0 = encoder quality mode */
    int audio_kbps;         /* 0 = quality-dependent default */
} Settings;

typedef struct Job Job;
struct Job {
    int id;
    char *url;
    char *hostname;
    char *title;            /* resolved title, NULL until known */
    JobState state;
    double percent;         /* -1 = unknown */
    char *detail;           /* live stage detail line */
    char *error;            /* concise failure reason */
    char *output_path;      /* final destination (once moved) */
    char *downloaded_path;  /* file inside job tmpdir after yt-dlp */
    char *convert_tmp_path; /* converted file inside job tmpdir */
    char *final_name;       /* destination basename (stem.ext) */
    char *tmpdir;
    char *encoder_used;     /* e.g. "H.264 / VA-API" */
    char *fallback_reason;  /* why software encoding was used after HW fail */
    char *hw_used;          /* "VA-API" / "NVENC" / NULL */
    gboolean cancelled;
    gboolean reader_eof;
    gboolean proc_done;
    int proc_exit;
    gboolean hw_retried;
    gboolean force_software;
    gboolean awaiting_probe;
    GSubprocess *proc;
    guint kill_id;
    guint io_id;
    int pipe_fd;
    GString *linebuf;
    GString *log;           /* tail of subprocess output */
    char *last_error_line;
    double duration_us;     /* from ffmpeg Duration: line, 0 = unknown */
    Settings snap;          /* snapshot taken when queued */
    /* GUI widgets (NULL in headless mode) */
    GtkWidget *row;
    GtkWidget *icon;
    GtkWidget *title_label;
    GtkWidget *detail_label;
    GtkWidget *pct_label;
    GtkWidget *progress;
    GtkWidget *action_btn;
    GtkWidget *action_icon;
    GtkWidget *action_label;
    GtkWidget *details_box;
    GtkWidget *chevron_icon;
    GtkWidget *details_label;
    char *speed_str;
    char *convert_base;
    char *completed_detail;
};

/* ------------------------------------------------------------------ */
/* Globals                                                            */
/* ------------------------------------------------------------------ */
static gboolean g_gui = FALSE;
static GList *g_jobs = NULL;             /* Job* list, queue order */
static int g_job_seq = 0;
static gboolean g_queue_running = FALSE; /* a Start-queue session is active */
static const int MAX_CONCURRENT = 2;
static int g_hw_vaapi = -1;              /* -1 unknown, 0 no, 1 yes (real encode) */
static int g_hw_nvenc = -1;
static gboolean g_probing_vaapi = FALSE;
static gboolean g_probing_nvenc = FALSE;
static GMainLoop *g_headless_loop = NULL;
static gboolean g_headless = FALSE;
static double g_cancel_after_sec = 0;
static gboolean g_retry_pending = FALSE; /* retry self-test in flight */

static char *g_ytdlp_main = NULL;        /* path to yt_dlp/__main__.py or NULL */
static char *g_ffmpeg = NULL;
static char *g_ffprobe = NULL;
static char *g_python = NULL;

/* GUI globals */
static GtkWidget *g_window = NULL;
static GtkWidget *g_textview = NULL;
static GtkTextBuffer *g_buffer = NULL;
static GtkWidget *g_validation_label = NULL;
static GtkWidget *g_placeholder = NULL;
static GtkWidget *g_format_dropdown = NULL;
static GtkWidget *g_muxer_dropdown = NULL;
static GtkWidget *g_venc_dropdown = NULL;
static GtkWidget *g_aenc_dropdown = NULL;
static GtkWidget *g_accel_dropdown = NULL;
static GtkWidget *g_compat_label = NULL;
static GtkWidget *g_path_label = NULL;
static GtkWidget *g_queue_listbox = NULL;
static GtkWidget *g_queue_count_label = NULL;
static GtkWidget *g_footer_summary = NULL;
static GtkWidget *g_start_btn = NULL;
static GtkWidget *g_add_btn = NULL;
static GtkWidget *g_apply_btn = NULL;
static GtkWidget *g_clear_btn = NULL;
static GtkWidget *g_page_box = NULL;
static GtkWidget *g_footer_box = NULL;
static GtkWidget *g_settings_row = NULL;
static gboolean g_narrow = FALSE;

static Settings g_cur;                   /* current GUI/headless settings */
static gboolean g_syncing_ui = FALSE;      /* guard: programmatic dropdown sync */
static GPtrArray *g_video_encoders = NULL; /* raw ffmpeg names */
static GPtrArray *g_audio_encoders = NULL;
static GPtrArray *g_muxers = NULL;
static GPtrArray *g_muxer_displays = NULL;  /* parallel to g_muxer_values */
static GPtrArray *g_muxer_values = NULL;
static GPtrArray *g_venc_displays = NULL;
static GPtrArray *g_venc_values = NULL;
static GPtrArray *g_aenc_displays = NULL;
static GPtrArray *g_aenc_values = NULL;
static GPtrArray *g_accel_values = NULL;    /* auto/vaapi/nvenc/cpu */
static GtkWidget *g_queue_active_label = NULL;
static GtkWidget *g_quality_grid = NULL;
static GtkWidget *g_quality_fields[4] = { NULL };
static GtkWidget *g_quality_drops[4] = { NULL };
static const int RES_VALUES[] = { 0, 4320, 2160, 1440, 1080, 720, 480 };
static const int VIDEO_KBPS[] = { 0, 2000, 5000, 10000, 20000, 40000, 80000 };
static const int AUDIO_KBPS[] = { 0, 128, 192, 256, 320 };
static const char *QUALITY_NAMES[] = { "Very high", "High", "Balanced" };
static GtkWidget *g_adv_box = NULL;
static GtkWidget *g_adv_chevron = NULL;
static GtkWidget *g_adv_grid = NULL;
static GtkWidget *g_f_container = NULL, *g_f_venc = NULL, *g_f_aenc = NULL, *g_f_accel = NULL;

/* Forward declarations */
static void update_job_ui(Job *job);
static gboolean kill_escalate_cb(gpointer data);
static void refresh_details_text(Job *job);
static void ensure_advanced_controls(void);
static void refresh_quality_controls(void);
static void update_chrome(void);
static void scheduler(void);
static void fail_job(Job *job, const char *reason);
static void finalize_cancelled(Job *job);
static void start_convert(Job *job);
static void launch_hardware_probes(void);
void verify_and_finish(Job *job, const char *candidate);
static gboolean on_window_close(GtkWidget *window, gpointer data);

/* ------------------------------------------------------------------ */
/* Small string helpers                                               */
/* ------------------------------------------------------------------ */
static char *trim_dup(const char *s)
{
    if (!s) return g_strdup("");
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') s++;
    size_t n = strlen(s);
    while (n > 0 && (s[n-1] == ' ' || s[n-1] == '\t' || s[n-1] == '\r' || s[n-1] == '\n')) n--;
    return g_strndup(s, n);
}

static gboolean streq0(const char *a, const char *b)
{
    return g_strcmp0(a ? a : "", b ? b : "") == 0;
}

static const char *path_basename(const char *path)
{
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

/* Strip final extension from a basename (returns new string). */
static char *stem_of(const char *filename)
{
    const char *dot = strrchr(filename, '.');
    if (dot && dot != filename) return g_strndup(filename, (gsize)(dot - filename));
    return g_strdup(filename);
}

static const char *ext_of(const char *filename)
{
    const char *dot = strrchr(filename, '.');
    return dot ? dot + 1 : "";
}

static char *bytes_to_string(GBytes *b)
{
    if (!b) return NULL;
    gsize sz = 0;
    const char *data = g_bytes_get_data(b, &sz);
    char *out = g_malloc(sz + 1);
    if (sz && data) memcpy(out, data, sz);
    out[sz] = 0;
    return out;
}

/* ------------------------------------------------------------------ */
/* URL validation                                                     */
/* ------------------------------------------------------------------ */
static gboolean valid_url(const char *raw, char **host_out)
{
    char *s = trim_dup(raw);
    gboolean ok = FALSE;
    if (host_out) *host_out = NULL;
    if (!*s || strchr(s, ' ') || strchr(s, '\t')) { g_free(s); return FALSE; }
    GUri *uri = g_uri_parse(s, G_URI_FLAGS_NONE, NULL);
    if (uri) {
        const char *scheme = g_uri_get_scheme(uri);
        const char *host = g_uri_get_host(uri);
        if (scheme && host && *host &&
            (strcmp(scheme, "http") == 0 || strcmp(scheme, "https") == 0)) {
            if (strchr(host, '.') || strcmp(host, "localhost") == 0 ||
                g_str_has_prefix(host, "[") || g_hostname_is_ip_address(host))
                ok = TRUE;
            else if (g_str_has_prefix(s, "http://127.") ||
                     g_str_has_prefix(s, "http://localhost") ||
                     g_str_has_prefix(s, "http://[::1]"))
                ok = TRUE;
            if (ok && host_out) *host_out = g_strdup(host);
        }
        g_uri_unref(uri);
    }
    g_free(s);
    return ok;
}

static char *hostname_of(const char *url)
{
    char *host = NULL;
    GUri *uri = g_uri_parse(url, G_URI_FLAGS_NONE, NULL);
    if (uri) {
        const char *h = g_uri_get_host(uri);
        if (h && *h) host = g_strdup(h);
        g_uri_unref(uri);
    }
    if (!host) host = g_strdup(url);
    return host;
}

/* ------------------------------------------------------------------ */
/* Presets                                                            */
/* ------------------------------------------------------------------ */
typedef struct {
    const char *id;        /* CLI name */
    const char *label;
    const char *muxer;
    const char *venc;
    const char *aenc;
    const char *ext;
    gboolean audio_only;
} PresetDef;

static const PresetDef PRESETS[N_PRESETS] = {
    [PRESET_ORIGINAL] = { "original", "Original / best quality", "", "", "", "", FALSE },
    [PRESET_MP4_H264] = { "mp4", "MP4 · H.264 / AAC", "mp4", "libx264", "aac", "mp4", FALSE },
    [PRESET_MP4_HEVC] = { "mp4-hevc", "MP4 · HEVC / AAC", "mp4", "libx265", "aac", "mp4", FALSE },
    [PRESET_MKV]      = { "mkv", "MKV · H.264 / AAC", "matroska", "libx264", "aac", "mkv", FALSE },
    [PRESET_WEBM]     = { "webm", "WebM · VP9 / Opus", "webm", "libvpx-vp9", "libopus", "webm", FALSE },
    [PRESET_MP3]      = { "mp3", "MP3 · audio only", "mp3", "", "libmp3lame", "mp3", TRUE },
    [PRESET_AAC]      = { "aac", "AAC · audio only (.m4a)", "mp4", "", "aac", "m4a", TRUE },
    [PRESET_FLAC]     = { "flac", "FLAC · audio only", "flac", "", "flac", "flac", TRUE },
    [PRESET_OPUS]     = { "opus", "Opus · audio only", "opus", "", "libopus", "opus", TRUE },
    [PRESET_COPY]     = { "copy", "Stream copy · no re-encode", "", "copy", "copy", "", FALSE },
    [PRESET_CUSTOM]   = { "custom", "Custom (Advanced)", "", "", "", "", FALSE },
};

static Preset preset_from_id(const char *id)
{
    for (int i = 0; i < N_PRESETS; i++)
        if (strcmp(PRESETS[i].id, id) == 0) return (Preset)i;
    return PRESET_ORIGINAL;
}

static const char *accel_from_string(const char *s, Accel *out)
{
    if (!s) { *out = ACCEL_AUTO; return "auto"; }
    if (strcmp(s, "cpu") == 0 || strcmp(s, "software") == 0) { *out = ACCEL_CPU; return "cpu"; }
    if (strcmp(s, "vaapi") == 0) { *out = ACCEL_VAAPI; return "vaapi"; }
    if (strcmp(s, "nvenc") == 0) { *out = ACCEL_NVENC; return "nvenc"; }
    *out = ACCEL_AUTO; return "auto";
}

static void settings_clear(Settings *s)
{
    g_free(s->muxer); g_free(s->venc); g_free(s->aenc);
    g_free(s->outdir); g_free(s->ext);
    memset(s, 0, sizeof(*s));
}

static void settings_copy(Settings *dst, const Settings *src)
{
    memset(dst, 0, sizeof(*dst));
    dst->preset = src->preset;
    dst->max_height = src->max_height;
    dst->quality = src->quality;
    dst->video_kbps = src->video_kbps;
    dst->audio_kbps = src->audio_kbps;
    dst->muxer = g_strdup(src->muxer ? src->muxer : "");
    dst->venc = g_strdup(src->venc ? src->venc : "");
    dst->aenc = g_strdup(src->aenc ? src->aenc : "");
    dst->accel = src->accel;
    dst->outdir = g_strdup(src->outdir ? src->outdir : "");
    dst->ext = g_strdup(src->ext ? src->ext : "");
    dst->audio_only = src->audio_only;
}

/* Apply a preset to a Settings struct (keeps accel + outdir). */
static void settings_apply_preset(Settings *s, Preset p)
{
    const PresetDef *d = &PRESETS[p];
    s->preset = p;
    g_free(s->muxer); s->muxer = g_strdup(d->muxer);
    g_free(s->venc); s->venc = g_strdup(d->venc);
    g_free(s->aenc); s->aenc = g_strdup(d->aenc);
    g_free(s->ext); s->ext = g_strdup(d->ext);
    s->audio_only = d->audio_only;
}

/* ------------------------------------------------------------------ */
/* Compatibility validation (plain language)                          */
/* ------------------------------------------------------------------ */
static gboolean is_audio_muxer(const char *m)
{
    static const char *names[] = { "mp3", "opus", "flac", "aac", "vorbis", "ogg", "wav", "wv", NULL };
    for (int i = 0; names[i]; i++) if (streq0(m, names[i])) return TRUE;
    return FALSE;
}

static gboolean enc_is_copy(const char *e) { return streq0(e, "copy"); }
static gboolean enc_is_none(const char *e) { return !e || !*e; }

static char *validate_combo(const char *muxer, const char *venc, const char *aenc)
{
    gboolean v_none = enc_is_none(venc);
    gboolean a_none = enc_is_none(aenc);
    if (v_none && a_none)
        return g_strdup("Nothing to encode: choose a video encoder, an audio encoder, or Stream copy.");
    if (is_audio_muxer(muxer) && !v_none && !enc_is_copy(venc))
        return g_strdup_printf(
            "%s is an audio-only format, so the video encoder \"%s\" cannot be used. "
            "Remove the video encoder, or choose MP4, MKV or WebM for video.",
            muxer, venc);
    if (streq0(muxer, "webm")) {
        if (!v_none && !enc_is_copy(venc) &&
            (strstr(venc, "264") || strstr(venc, "265") || strstr(venc, "hevc") ||
             strstr(venc, "x264") || strstr(venc, "x265") || strstr(venc, "mpeg4")))
            return g_strdup("WebM needs VP8 or VP9 video. H.264/HEVC will not work in a WebM file. "
                            "Choose libvpx-vp9, or pick the MP4 or MKV muxer.");
        if (!a_none && !enc_is_copy(aenc) &&
            (streq0(aenc, "aac") || strstr(aenc, "mp3")))
            return g_strdup("WebM needs Opus or Vorbis audio. Choose libopus (or Stream copy), "
                            "or pick the MP4 or MKV muxer.");
    }
    if (streq0(muxer, "mp4") || streq0(muxer, "mov") || streq0(muxer, "ipod")) {
        if (!v_none && !enc_is_copy(venc) && strstr(venc, "vpx"))
            return g_strdup("VP9 in an MP4 file will not play in most players. "
                            "Use the WebM or MKV muxer, or H.264 for MP4.");
        if (!a_none && !enc_is_copy(aenc) &&
            (strstr(aenc, "opus") || strstr(aenc, "vorbis") || streq0(aenc, "flac")))
            return g_strdup("That audio encoder is not normally playable inside MP4. "
                            "Use AAC audio for MP4, or the MKV/WebM muxer.");
    }
    if (streq0(muxer, "mp3") && !a_none && !enc_is_copy(aenc) && !strstr(aenc, "mp3"))
        return g_strdup("An MP3 file needs an MP3 audio encoder (libmp3lame).");
    if (streq0(muxer, "flac") && !a_none && !enc_is_copy(aenc) && !streq0(aenc, "flac"))
        return g_strdup("A FLAC file needs the FLAC audio encoder.");
    if (streq0(muxer, "opus") && !a_none && !enc_is_copy(aenc) && !strstr(aenc, "opus"))
        return g_strdup("An Opus file needs the libopus audio encoder.");
    if (streq0(muxer, "aac") && !a_none && !enc_is_copy(aenc) && !streq0(aenc, "aac"))
        return g_strdup("A raw AAC file needs the AAC audio encoder.");
    return NULL;
}

static char *validate_settings(const Settings *s)
{
    if (s->preset == PRESET_ORIGINAL) return NULL;
    return validate_combo(s->muxer, s->venc, s->aenc);
}

/* ------------------------------------------------------------------ */
/* Encoder name mapping                                               */
/* ------------------------------------------------------------------ */
static const char *software_equiv(const char *enc)
{
    if (!enc || !*enc || enc_is_copy(enc)) return enc;
    if (strstr(enc, "vaapi") || strstr(enc, "nvenc")) {
        if (strstr(enc, "264") || strstr(enc, "x264")) return "libx264";
        if (strstr(enc, "265") || strstr(enc, "hevc")) return "libx265";
        if (strstr(enc, "vp9")) return "libvpx-vp9";
        if (strstr(enc, "vp8")) return "libvpx";
        if (strstr(enc, "av1")) return "libaom-av1";
        return "libx264";
    }
    return enc;
}

static const char *vaapi_equiv(const char *enc)
{
    if (!enc || !*enc || enc_is_copy(enc)) return NULL;
    if (strstr(enc, "vaapi")) return enc;
    if (strstr(enc, "264") || strstr(enc, "x264")) return "h264_vaapi";
    if (strstr(enc, "265") || strstr(enc, "hevc")) return "hevc_vaapi";
    if (strstr(enc, "vp9")) return "vp9_vaapi";
    if (strstr(enc, "vp8")) return "vp8_vaapi";
    if (strstr(enc, "av1")) return "av1_vaapi";
    if (strstr(enc, "mpeg2")) return "mpeg2_vaapi";
    if (strstr(enc, "mjpeg")) return "mjpeg_vaapi";
    return NULL;
}

static const char *nvenc_equiv(const char *enc)
{
    if (!enc || !*enc || enc_is_copy(enc)) return NULL;
    if (strstr(enc, "nvenc")) return enc;
    if (strstr(enc, "264") || strstr(enc, "x264")) return "h264_nvenc";
    if (strstr(enc, "265") || strstr(enc, "hevc")) return "hevc_nvenc";
    if (strstr(enc, "av1")) return "av1_nvenc";
    return NULL;
}

static const char *codec_display(const char *enc)
{
    if (!enc || !*enc) return "";
    if (enc_is_copy(enc)) return "stream copy";
    if (strstr(enc, "264") || strstr(enc, "x264")) return "H.264";
    if (strstr(enc, "265") || strstr(enc, "hevc") || strstr(enc, "x265")) return "HEVC";
    if (strstr(enc, "vp9")) return "VP9";
    if (strstr(enc, "vp8")) return "VP8";
    if (strstr(enc, "av1")) return "AV1";
    if (strstr(enc, "aac")) return "AAC";
    if (strstr(enc, "opus")) return "Opus";
    if (strstr(enc, "mp3") || strstr(enc, "lame")) return "MP3";
    if (strstr(enc, "flac")) return "FLAC";
    if (strstr(enc, "vorbis")) return "Vorbis";
    return enc;
}

static const char *muxer_to_ext(const char *muxer, const char *hint, gboolean audio_only)
{
    if (hint && *hint) return hint;
    if (streq0(muxer, "matroska")) return "mkv";
    if (streq0(muxer, "mp4") || streq0(muxer, "mov") || streq0(muxer, "ipod"))
        return audio_only ? "m4a" : "mp4";
    if (!muxer || !*muxer) return "mp4";
    return muxer;
}

/* ------------------------------------------------------------------ */
/* Filesystem helpers                                                 */
/* ------------------------------------------------------------------ */
static gboolean rm_rf(const char *path)
{
    GFile *f = g_file_new_for_path(path);
    GError *err = NULL;
    gboolean ok = g_file_delete(f, NULL, &err);
    if (!ok && err) {
        g_clear_error(&err);
        GDir *d = g_dir_open(path, 0, NULL);
        if (d) {
            const char *name;
            while ((name = g_dir_read_name(d)) != NULL) {
                char *child = g_build_path("/", path, name, NULL);
                rm_rf(child);
                g_free(child);
            }
            g_dir_close(d);
            ok = g_file_delete(f, NULL, &err);
        }
    }
    g_clear_error(&err);
    g_object_unref(f);
    return ok;
}

static void cleanup_tmpdir(Job *job)
{
    if (job->tmpdir && *job->tmpdir) rm_rf(job->tmpdir);
}

/* Preserve existing files: "name (1).ext", "name (2).ext", ... */
static char *unique_dest_path(const char *dir, const char *filename)
{
    char *candidate = g_build_path("/", dir, filename, NULL);
    if (!g_file_test(candidate, G_FILE_TEST_EXISTS)) return candidate;
    char *stem = stem_of(filename);
    const char *ext = ext_of(filename);
    for (int n = 1; n < 10000; n++) {
        char *alt = (*ext) ? g_strdup_printf("%s (%d).%s", stem, n, ext)
                           : g_strdup_printf("%s (%d)", stem, n);
        g_free(candidate);
        candidate = g_build_path("/", dir, alt, NULL);
        g_free(alt);
        if (!g_file_test(candidate, G_FILE_TEST_EXISTS)) break;
    }
    g_free(stem);
    return candidate;
}

/* Largest regular file in dir (used if yt-dlp --print path is missing). */
static char *largest_file_in(const char *dir)
{
    GDir *d = g_dir_open(dir, 0, NULL);
    if (!d) return NULL;
    char *best = NULL;
    guint64 best_size = 0;
    const char *name;
    while ((name = g_dir_read_name(d)) != NULL) {
        if (g_str_has_suffix(name, ".part") || g_str_has_suffix(name, ".ytdl") ||
            g_str_has_suffix(name, ".temp"))
            continue;
        char *p = g_build_path("/", dir, name, NULL);
        if (g_file_test(p, G_FILE_TEST_IS_REGULAR)) {
            GFile *pf = g_file_new_for_path(p);
            GFileInfo *info = g_file_query_info(pf,
                G_FILE_ATTRIBUTE_STANDARD_SIZE, G_FILE_QUERY_INFO_NONE, NULL, NULL);
            g_object_unref(pf);
            guint64 sz = info ? g_file_info_get_size(info) : 0;
            if (sz > best_size) { best_size = sz; g_free(best); best = p; }
            else g_free(p);
            if (info) g_object_unref(info);
        } else g_free(p);
    }
    g_dir_close(d);
    return best;
}

static char *human_size(guint64 bytes)
{
    if (bytes < 1024) return g_strdup_printf("%" G_GUINT64_FORMAT " B", bytes);
    if (bytes < 1024 * 1024) return g_strdup_printf("%.1f KiB", bytes / 1024.0);
    if (bytes < 1024ULL * 1024 * 1024) return g_strdup_printf("%.1f MiB", bytes / (1024.0 * 1024.0));
    return g_strdup_printf("%.1f GiB", bytes / (1024.0 * 1024.0 * 1024.0));
}

/* ------------------------------------------------------------------ */
/* Tool discovery                                                     */
/* ------------------------------------------------------------------ */
static gboolean file_is_ytdlp_checkout(const char *dir)
{
    char *p = g_build_path("/", dir, "yt_dlp", "__main__.py", NULL);
    gboolean ok = g_file_test(p, G_FILE_TEST_EXISTS);
    g_free(p);
    return ok;
}

static void discover_tools(void)
{
    const char *env_main = g_getenv("FASTDLP_YTDLP_MAIN");
    const char *env_dir = g_getenv("FASTDLP_YTDLP_DIR");
    if (env_main && g_file_test(env_main, G_FILE_TEST_EXISTS))
        g_ytdlp_main = g_strdup(env_main);
    else if (env_dir && file_is_ytdlp_checkout(env_dir)) {
        g_ytdlp_main = g_build_path("/", env_dir, "yt_dlp", "__main__.py", NULL);
    }
#ifdef FASTDLP_YTDLP_DIR
    if (!g_ytdlp_main && file_is_ytdlp_checkout(FASTDLP_YTDLP_DIR))
        g_ytdlp_main = g_build_path("/", FASTDLP_YTDLP_DIR, "yt_dlp", "__main__.py", NULL);
#endif
    if (!g_ytdlp_main) {
        char *exe = g_file_read_link("/proc/self/exe", NULL);
        if (exe) {
            char *bin_dir = g_path_get_dirname(exe);
            char *cands[] = {
                g_build_path("/", bin_dir, "..", "share", "fastdlp", "yt-dlp", NULL),
                g_build_path("/", bin_dir, "..", "vendor", "yt-dlp", NULL),
                g_build_path("/", bin_dir, "vendor", "yt-dlp", NULL),
                NULL
            };
            for (int i = 0; cands[i]; i++) {
                if (file_is_ytdlp_checkout(cands[i])) {
                    g_ytdlp_main = g_build_path("/", cands[i], "yt_dlp", "__main__.py", NULL);
                    break;
                }
            }
            for (int i = 0; cands[i]; i++) g_free(cands[i]);
            g_free(bin_dir);
            g_free(exe);
        }
    }
    const char *fe = g_getenv("FASTDLP_FFMPEG");
    g_ffmpeg = fe ? g_strdup(fe) : g_find_program_in_path("ffmpeg");
    if (!g_ffmpeg) g_ffmpeg = g_strdup("ffmpeg");
    const char *fp = g_getenv("FASTDLP_FFPROBE");
    g_ffprobe = fp ? g_strdup(fp) : g_find_program_in_path("ffprobe");
    if (!g_ffprobe) g_ffprobe = g_strdup("ffprobe");
    const char *py = g_getenv("FASTDLP_PYTHON");
    g_python = py ? g_strdup(py) : g_find_program_in_path("python3");
    if (!g_python) g_python = g_strdup("python3");
}

/* ------------------------------------------------------------------ */
/* Logging helpers                                                    */
/* ------------------------------------------------------------------ */
static void job_log_append(Job *job, const char *line)
{
    /* Bound both a single diagnostic and the retained tail. */
    const gsize limit = 8 * 1024;
    gsize len = strlen(line);
    if (len > limit - 1) { line += len - (limit - 1); len = limit - 1; }
    if (job->log->len + len + 1 > limit)
        g_string_erase(job->log, 0, job->log->len + len + 1 - limit);
    g_string_append_len(job->log, line, len);
    g_string_append_c(job->log, '\n');
    if (strstr(line, "ERROR:") || strstr(line, "Error") || strstr(line, "error")) {
        char *t = trim_dup(line);
        g_free(job->last_error_line);
        job->last_error_line = t;
    }
}

static char *concise_reason(Job *job, const char *fallback_msg)
{
    const char *src = NULL;
    if (job->last_error_line && *job->last_error_line) src = job->last_error_line;
    else if (fallback_msg && *fallback_msg) src = fallback_msg;
    if (!src) return g_strdup("The operation failed. Open Details for the full log.");
    char *s = trim_dup(src);
    for (;;) {
        if (g_str_has_prefix(s, "[download] ")) { char *n = g_strdup(s + 11); g_free(s); s = n; continue; }
        if (g_str_has_prefix(s, "ERROR:")) { char *n = trim_dup(s + 6); g_free(s); s = n; continue; }
        if (g_str_has_prefix(s, "ffmpeg: ")) { char *n = g_strdup(s + 8); g_free(s); s = n; continue; }
        break;
    }
    char *utf8 = g_utf8_make_valid(s, -1);
    g_free(s); s = utf8;
    if (g_utf8_strlen(s, -1) > 140) *g_utf8_offset_to_pointer(s, 137) = 0;
    if (!*s) { g_free(s); return g_strdup("The operation failed. Open Details for the full log."); }
    return s;
}

static void set_detail(Job *job, const char *text)
{
    g_free(job->detail);
    job->detail = g_strdup(text ? text : "");
}

/* ------------------------------------------------------------------ */
/* Hardware probe: a short REAL encode, never just -encoders listing. */
/* Runs fully async on the main loop (no extra threads/arenas).       */
/* ------------------------------------------------------------------ */
typedef struct { int kind; /* 0=vaapi 1=nvenc */ int ok; } ProbeResult;

static void probe_finish(ProbeResult *r)
{
    if (r->kind == 0) { g_hw_vaapi = r->ok; g_probing_vaapi = FALSE; }
    else { g_hw_nvenc = r->ok; g_probing_nvenc = FALSE; }
    if (!g_gui)
        printf("[fastdlp] hardware probe: %s %s\n",
               r->kind == 0 ? "VA-API" : "NVENC", r->ok ? "available" : "unavailable");
    g_free(r);
    for (GList *l = g_jobs; l; l = l->next) {
        Job *job = l->data;
        if (job->awaiting_probe && job->state == JOB_CONVERTING) {
            job->awaiting_probe = FALSE;
            start_convert(job);
        }
    }
    malloc_trim(0);
}

static void on_probe_done(GObject *source, GAsyncResult *result, gpointer data)
{
    ProbeResult *r = (ProbeResult *)data;
    GSubprocess *proc = G_SUBPROCESS(source);
    GBytes *outb = NULL, *errb = NULL;
    GError *err = NULL;
    gboolean ok = g_subprocess_communicate_finish(proc, result, &outb, &errb, &err);
    g_clear_error(&err);
    if (outb) g_bytes_unref(outb);
    if (errb) g_bytes_unref(errb);
    /* communicate_finish only reports transport success; the exit code
       decides. get_exit_status asserts if signaled, so check that first. */
    if (ok && !g_subprocess_get_if_signaled(proc) &&
        g_subprocess_get_exit_status(proc) == 0)
        r->ok = 1;
    else
        r->ok = 0;
    g_object_unref(proc);
    probe_finish(r);
}

static void launch_one_probe(int kind)
{
    ProbeResult *r = g_new0(ProbeResult, 1);
    r->kind = kind; r->ok = 0;
    GStrv args = g_new0(char *, 32);
    int n = 0;
    if (kind == 0) {
        const char *dev = "/dev/dri/renderD128";
        if (!g_file_test(dev, G_FILE_TEST_EXISTS)) {
            const char *names[] = { "/dev/dri/renderD129", "/dev/dri/renderD128", NULL };
            dev = NULL;
            for (int i = 0; names[i]; i++) if (g_file_test(names[i], G_FILE_TEST_EXISTS)) { dev = names[i]; break; }
            if (!dev) { g_free(args); probe_finish(r); return; }
        }
        args[n++] = g_ffmpeg; args[n++] = "-hide_banner"; args[n++] = "-loglevel";
        args[n++] = "error"; args[n++] = "-y"; args[n++] = "-vaapi_device";
        args[n++] = (char *)dev; args[n++] = "-f"; args[n++] = "lavfi";
        args[n++] = "-i"; args[n++] = "testsrc=size=320x240:rate=5:duration=1";
        args[n++] = "-frames:v"; args[n++] = "5"; args[n++] = "-vf";
        args[n++] = "format=nv12,hwupload"; args[n++] = "-c:v"; args[n++] = "h264_vaapi";
    } else {
        args[n++] = g_ffmpeg; args[n++] = "-hide_banner"; args[n++] = "-loglevel";
        args[n++] = "error"; args[n++] = "-y"; args[n++] = "-f"; args[n++] = "lavfi";
        args[n++] = "-i"; args[n++] = "testsrc=size=320x240:rate=5:duration=1";
        args[n++] = "-frames:v"; args[n++] = "5"; args[n++] = "-c:v"; args[n++] = "h264_nvenc";
    }
    args[n++] = "-an"; args[n++] = "-f"; args[n++] = "null"; args[n++] = "-";
    args[n] = NULL;
    GError *err = NULL;
    GSubprocess *proc = g_subprocess_newv((const char *const *)args,
        G_SUBPROCESS_FLAGS_STDOUT_SILENCE | G_SUBPROCESS_FLAGS_STDERR_SILENCE, &err);
    g_free(args);
    if (!proc) {
        g_clear_error(&err);
        probe_finish(r);
        return;
    }
    g_subprocess_communicate_async(proc, NULL, NULL, on_probe_done, r);
}

static void launch_hardware_probes(void)
{
    if (g_hw_vaapi < 0 && !g_probing_vaapi) {
        g_probing_vaapi = TRUE;
        launch_one_probe(0);
    }
    if (g_hw_nvenc < 0 && !g_probing_nvenc) {
        g_probing_nvenc = TRUE;
        launch_one_probe(1);
    }
}

/* ------------------------------------------------------------------ */
/* Job lifecycle                                                      */
/* ------------------------------------------------------------------ */
static gboolean job_is_terminal(Job *job)
{
    return job->state == JOB_COMPLETED || job->state == JOB_FAILED || job->state == JOB_CANCELLED;
}
static gboolean job_is_active(Job *job)
{
    return job->state == JOB_DOWNLOADING || job->state == JOB_CONVERTING || job->state == JOB_VERIFYING;
}
static int count_active(void)
{
    int n = 0;
    for (GList *l = g_jobs; l; l = l->next) if (job_is_active(l->data)) n++;
    return n;
}

static void check_headless_done(void)
{
    if (!g_headless || !g_headless_loop) return;
    if (g_retry_pending) return; /* retry self-test will decide completion */
    for (GList *l = g_jobs; l; l = l->next) {
        Job *job = l->data;
        if (job->state == JOB_QUEUED || job_is_active(job)) return;
    }
    g_main_loop_quit(g_headless_loop);
}

static void on_job_terminal(Job *job)
{
    if (job->kill_id) { g_source_remove(job->kill_id); job->kill_id = 0; }
    /* Release streaming capacity after each job, including unusually long lines. */
    if (job->linebuf) { g_string_free(job->linebuf, TRUE); job->linebuf = NULL; }
    if (job->log) {
        char *tail = g_strdup(job->state == JOB_COMPLETED ? "" : job->log->str);
        g_string_free(job->log, TRUE); job->log = g_string_new(tail); g_free(tail);
    }
    gboolean any_pending = FALSE;
    for (GList *l = g_jobs; l; l = l->next) {
        Job *j = l->data;
        if (j->state == JOB_QUEUED || job_is_active(j)) { any_pending = TRUE; break; }
    }
    if (!any_pending) g_queue_running = FALSE;
    update_job_ui(job);
    update_chrome();
    scheduler();
    check_headless_done();
    malloc_trim(0);
}

static void fail_job(Job *job, const char *reason)
{
    if (job_is_terminal(job)) return;
    cleanup_tmpdir(job);
    job->state = JOB_FAILED;
    g_free(job->error);
    job->error = concise_reason(job, reason);
    set_detail(job, job->error);
    job->percent = -1;
    if (!g_gui) {
        printf("[fastdlp] job %d FAILED: %s\n", job->id, job->error);
        if (job->log && job->log->len) {
            const char *tail = job->log->str;
            if (job->log->len > 1500) tail += job->log->len - 1500;
            printf("[fastdlp] log tail:\n%s\n", tail);
        }
    }
    on_job_terminal(job);
}

static void finalize_cancelled(Job *job)
{
    if (job->state == JOB_COMPLETED) return;
    cleanup_tmpdir(job);
    job->state = JOB_CANCELLED;
    set_detail(job, "Cancelled");
    job->percent = -1;
    if (!g_gui)
        printf("[fastdlp] job %d CANCELLED\n", job->id);
    on_job_terminal(job);
}

static void cancel_job(Job *job)
{
    if (job_is_terminal(job)) return;
    job->cancelled = TRUE;
    if (job->state == JOB_QUEUED) {
        finalize_cancelled(job);
        return;
    }
    if (!job->proc) { job->awaiting_probe = FALSE; finalize_cancelled(job); return; }
    g_subprocess_send_signal(job->proc, SIGTERM);
    if (!job->kill_id) job->kill_id = g_timeout_add(3000, kill_escalate_cb, job);
    set_detail(job, "Cancelling…");
    update_job_ui(job);
    check_headless_done();
}

/* Escalate to SIGKILL if a child ignores SIGTERM. */
static gboolean kill_escalate_cb(gpointer data)
{
    Job *job = (Job *)data;
    job->kill_id = 0;
    if (!job_is_terminal(job) && job->proc && job->cancelled)
        g_subprocess_send_signal(job->proc, SIGKILL);
    return G_SOURCE_REMOVE;
}

/* ------------------------------------------------------------------ */
/* Streaming line reader shared by download + convert stages          */
/* ------------------------------------------------------------------ */
static void download_maybe_advance(Job *job);
static void convert_maybe_advance(Job *job);

static void process_line(Job *job, const char *line)
{
    if (g_getenv("FASTDLP_DEBUG_LINES"))
        printf("[fastdlp-debug] job %d: %s\n", job->id, line);
    job_log_append(job, line);
    if (job->state == JOB_DOWNLOADING) {
        /* --- yt-dlp line parsing --- */
        char *t = trim_dup(line);
        if (job->tmpdir && *job->tmpdir && g_str_has_prefix(t, job->tmpdir) &&
            g_file_test(t, G_FILE_TEST_EXISTS) && !job->downloaded_path) {
            job->downloaded_path = g_strdup(t);
            char *base = g_strdup(path_basename(t));
            char *stem = stem_of(base);
            if (!job->title) job->title = stem; else g_free(stem);
            g_free(base);
        } else if (strstr(line, "Destination:")) {
            const char *p = strstr(line, "Destination:");
            char *dest = trim_dup(p + strlen("Destination:"));
            if (!job->downloaded_path) job->downloaded_path = g_strdup(dest);
            if (!job->title) {
                char *base = g_strdup(path_basename(dest));
                job->title = stem_of(base);
                g_free(base);
            }
            g_free(dest);
        } else if (strstr(line, "[info]") && !job->title) {
            const char *b = strchr(line, ']');
            if (b) {
                b++;
                while (*b == ' ') b++;
                const char *colon = strstr(b, ": Downloading");
                if (!colon) colon = strstr(b, ": Requesting");
                if (!colon) colon = strstr(b, ": Extracting");
                if (colon) job->title = g_strndup(b, (gsize)(colon - b));
            }
        }
        if (strstr(line, "[download]") && strchr(line, '%')) {
            const char *pct = strchr(line, '%');
            const char *numend = pct;
            while (numend > line && (g_ascii_isdigit(*(numend-1)) || *(numend-1) == '.')) numend--;
            if (pct > numend) {
                double v = g_ascii_strtod(numend, NULL);
                if (v >= 0 && v <= 100) job->percent = v;
            }
            char *speed = NULL, *eta = NULL;
            const char *at = strstr(line, " at ");
            if (at) {
                at += 4;
                while (*at == ' ') at++;
                const char *e = at;
                while (*e && *e != ' ' && *e != '\r') e++;
                speed = g_strndup(at, (gsize)(e - at));
                if (strcmp(speed, "Unknown") == 0) { g_free(speed); speed = NULL; }
            }
            const char *et = strstr(line, "ETA ");
            if (et) {
                et += 4;
                while (*et == ' ') et++;
                const char *e = et;
                while (*e && *e != ' ' && *e != '\r') e++;
                eta = g_strndup(et, (gsize)(e - et));
                if (strcmp(eta, "Unknown") == 0) { g_free(eta); eta = NULL; }
            }
            if (job->percent >= 0 && job->percent < 100) {
                if (speed && eta) set_detail(job, g_strdup_printf("Downloading · %s · %s remaining", speed, eta));
                else if (speed) set_detail(job, g_strdup_printf("Downloading · %s", speed));
                else set_detail(job, "Downloading");
            } else if (job->percent >= 100) {
                set_detail(job, "Downloading · finishing");
            }
            g_free(speed); g_free(eta);
        } else if (strstr(line, "[download]") && strstr(line, "ETA")) {
            const char *et = strstr(line, "ETA ");
            if (et) {
                et += 4;
                char *eta = trim_dup(et);
                char *sp = strstr(eta, " at ");
                if (sp) *sp = 0;
                set_detail(job, g_strdup_printf("Downloading · %s remaining", eta));
                g_free(eta);
            }
        }
        g_free(t);
        if (!job->detail || !*job->detail) set_detail(job, "Downloading");
    } else if (job->state == JOB_CONVERTING) {
        /* --- ffmpeg -progress pipe:1 parsing --- */
        char *t = trim_dup(line);
        if (g_str_has_prefix(t, "out_time_us=")) {
            double us = g_ascii_strtod(t + strlen("out_time_us="), NULL);
            if (us >= 0 && job->duration_us > 0)
                job->percent = CLAMP(us * 100.0 / job->duration_us, 0.0, 100.0);
        } else if (g_str_has_prefix(t, "speed=")) {
            const char *v = t + strlen("speed=");
            double sp = g_ascii_strtod(v, NULL);
            if (sp > 0) {
                g_free(job->speed_str);
                job->speed_str = g_strdup(v);
                if (job->convert_base) {
                    char *sv = g_strdup(job->speed_str);
                    size_t sl = strlen(sv);
                    if (sl && sv[sl-1] == 'x') sv[sl-1] = 0;
                    char *d = g_strdup_printf("%s · %s× realtime", job->convert_base, sv);
                    set_detail(job, d);
                    g_free(d); g_free(sv);
                }
            }
        } else if (g_str_has_prefix(t, "Duration:")) {
            int h = 0, m = 0; double sec = 0;
            if (sscanf(t + 9, "%d:%d:%lf", &h, &m, &sec) == 3) {
                job->duration_us = ((h * 3600.0 + m * 60.0 + sec) * 1000000.0);
            }
        } else if (strstr(t, "Duration:") && !job->duration_us) {
            const char *d = strstr(t, "Duration:");
            int h = 0, m = 0; double sec = 0;
            if (sscanf(d + 9, "%d:%d:%lf", &h, &m, &sec) == 3)
                job->duration_us = ((h * 3600.0 + m * 60.0 + sec) * 1000000.0);
        }
        g_free(t);
    }
    update_job_ui(job);
}

static void consume_output(Job *job, const char *buf, gsize len)
{
    for (gsize i = 0; i < len; i++) {
        if (buf[i] == '\n' || buf[i] == '\r') {
            char *valid = g_utf8_make_valid(job->linebuf->str, job->linebuf->len);
            char *line = trim_dup(valid);
            if (*line) process_line(job, line);
            g_free(valid); g_free(line);
            g_string_truncate(job->linebuf, 0);
        } else if (buf[i]) {
            /* Keep the tail of pathological lines without unbounded allocations. */
            if (job->linebuf->len >= 16 * 1024) g_string_erase(job->linebuf, 0, 8 * 1024);
            g_string_append_c(job->linebuf, buf[i]);
        }
    }
}

static gboolean on_pipe_ready(GIOChannel *channel, GIOCondition condition, gpointer data)
{
    Job *job = data;
    (void)channel; (void)condition;
    char buf[8192];
    /* Limit work per dispatch so a noisy process cannot starve GTK. */
    for (int batch = 0; batch < 16; batch++) {
        ssize_t n = read(job->pipe_fd, buf, sizeof(buf));
        if (n > 0) { consume_output(job, buf, n); continue; }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
        if (job->linebuf->len) consume_output(job, "\n", 1);
        job->reader_eof = TRUE;
        job->io_id = 0;
        if (job->state == JOB_DOWNLOADING) download_maybe_advance(job);
        else if (job->state == JOB_CONVERTING) convert_maybe_advance(job);
        return G_SOURCE_REMOVE;
    }
    update_job_ui(job);
    return G_SOURCE_CONTINUE;
}

static void attach_pipe_watch(Job *job)
{
    GInputStream *pipe = g_subprocess_get_stdout_pipe(job->proc);
    job->pipe_fd = g_unix_input_stream_get_fd(G_UNIX_INPUT_STREAM(pipe));
    int flags = fcntl(job->pipe_fd, F_GETFL, 0);
    if (flags >= 0) fcntl(job->pipe_fd, F_SETFL, flags | O_NONBLOCK);
    if (!job->linebuf) job->linebuf = g_string_new("");
    g_string_truncate(job->linebuf, 0);
    GIOChannel *ch = g_io_channel_unix_new(job->pipe_fd);
    job->io_id = g_io_add_watch(ch, G_IO_IN | G_IO_HUP | G_IO_ERR, on_pipe_ready, job);
    g_io_channel_unref(ch);
    if (g_getenv("FASTDLP_DEBUG_LINES"))
        printf("[fastdlp-debug] attach job %d fd=%d watch=%u flags=%d\n", job->id, job->pipe_fd, job->io_id, flags);
}

static void on_proc_wait(GObject *source, GAsyncResult *result, gpointer data)
{
    Job *job = (Job *)data;
    GSubprocess *proc = G_SUBPROCESS(source);
    GError *err = NULL;
    gboolean ok = g_subprocess_wait_finish(proc, result, &err);
    g_clear_error(&err);
    job->proc_done = TRUE;
    /* get_exit_status asserts unless the child exited normally;
       wait_check distinguishes clean exit without that assertion. */
    {
        GError *cerr = NULL;
        gboolean clean = g_subprocess_wait_check(proc, NULL, &cerr);
        g_clear_error(&cerr);
        job->proc_exit = clean ? 0 : 1;
        (void)ok;
    }
    if (job->state == JOB_DOWNLOADING) download_maybe_advance(job);
    else if (job->state == JOB_CONVERTING) convert_maybe_advance(job);
}

/* ------------------------------------------------------------------ */
/* Stage 1: download with yt-dlp                                      */
/* ------------------------------------------------------------------ */
static gboolean job_needs_convert(Job *job)
{
    Settings *s = &job->snap;
    if (s->preset == PRESET_ORIGINAL) return FALSE;
    if (enc_is_copy(s->venc) && enc_is_copy(s->aenc)) {
        if (!s->muxer || !*s->muxer) return FALSE;
        return TRUE;
    }
    if (enc_is_none(s->venc) && enc_is_none(s->aenc)) return FALSE;
    return TRUE;
}

static void download_maybe_advance(Job *job)
{
    if (!job->reader_eof || !job->proc_done) return;
    if (job->proc) { g_clear_object(&job->proc); }
    if (job->cancelled) { finalize_cancelled(job); return; }
    if (job->proc_exit != 0) {
        char *msg = g_strdup_printf("Download failed (exit %d)", job->proc_exit);
        fail_job(job, msg);
        g_free(msg);
        return;
    }
    if (!job->downloaded_path || !g_file_test(job->downloaded_path, G_FILE_TEST_EXISTS)) {
        g_free(job->downloaded_path);
        job->downloaded_path = largest_file_in(job->tmpdir);
    }
    if (!job->downloaded_path) {
        fail_job(job, "yt-dlp finished but no file was produced.");
        return;
    }
    if (!job->title) {
        char *base = g_strdup(path_basename(job->downloaded_path));
        job->title = stem_of(base);
        g_free(base);
    }
    job->percent = -1;
    if (!g_gui) printf("[fastdlp] job %d downloaded: %s\n", job->id, job->downloaded_path);
    if (job_needs_convert(job)) {
        job->state = JOB_CONVERTING;
        set_detail(job, "Converting");
        start_convert(job);
    } else {
        job->state = JOB_VERIFYING;
        set_detail(job, "Verifying");
        update_job_ui(job);
        verify_and_finish(job, job->downloaded_path);
    }
    update_job_ui(job);
}

static char *download_format(const Settings *s)
{
    if (s->audio_only) return g_strdup("bestaudio/best");
    if (s->max_height > 0)
        return g_strdup_printf("bv*[height<=?%d]+ba/best[height<=?%d]",
                               s->max_height, s->max_height);
    return g_strdup("bv*+ba/best");
}

static void start_download(Job *job)
{
    Settings *s = &job->snap;
    char *tmpl = g_strdup_printf("%s/.fastdlp-tmp/job-%d-%d", s->outdir, job->id, (int)getpid());
    job->tmpdir = tmpl;
    if (g_mkdir_with_parents(job->tmpdir, 0755) != 0) {
        char *msg = g_strdup_printf("Could not create a temporary folder in %s. Check the Save-to folder.", s->outdir);
        fail_job(job, msg);
        g_free(msg);
        return;
    }
    char *fmt = download_format(s);
    char *out_tmpl = g_build_path("/", job->tmpdir, "%(title)s.%(ext)s", NULL);

    GPtrArray *argv = g_ptr_array_new_with_free_func(g_free);
    if (g_ytdlp_main) {
        g_ptr_array_add(argv, g_strdup(g_python));
        g_ptr_array_add(argv, g_strdup(g_ytdlp_main));
    } else {
        g_ptr_array_add(argv, g_strdup("yt-dlp"));
    }
    char *ffdir = g_path_get_dirname(g_ffmpeg);
    g_ptr_array_add(argv, g_strdup("--ignore-config"));
    g_ptr_array_add(argv, g_strdup("--no-cache-dir"));
    g_ptr_array_add(argv, g_strdup("--newline"));
    g_ptr_array_add(argv, g_strdup("--no-playlist"));
    g_ptr_array_add(argv, g_strdup("--ffmpeg-location"));
    g_ptr_array_add(argv, g_strdup(ffdir));
    /* YouTube HLS can lack timestamps that Matroska requires for stream copy. */
    if (streq0(s->muxer, "mp4") && !s->audio_only) {
        GUri *uri = g_uri_parse(job->url, G_URI_FLAGS_PARSE_RELAXED, NULL);
        const char *host = uri ? g_uri_get_host(uri) : NULL;
        char *domain = host ? g_ascii_strdown(host, -1) : NULL;
        if (domain && (streq0(domain, "youtube.com") ||
                       g_str_has_suffix(domain, ".youtube.com") || streq0(domain, "youtu.be"))) {
            g_ptr_array_add(argv, g_strdup("--merge-output-format"));
            g_ptr_array_add(argv, g_strdup("mp4"));
        }
        g_free(domain);
        if (uri) g_uri_unref(uri);
    }
    /* NOTE: --print after_move:filepath was removed: with --print present,
       yt-dlp emits no live progress lines until exit (verified empirically).
       The downloaded path is recovered from the Destination: line and,
       for merged formats, by scanning the job tmpdir at completion. */
    g_ptr_array_add(argv, g_strdup("-f"));
    g_ptr_array_add(argv, fmt);
    g_ptr_array_add(argv, g_strdup("-S"));
    g_ptr_array_add(argv, g_strdup("res,fps,br"));
    g_ptr_array_add(argv, g_strdup("-o"));
    g_ptr_array_add(argv, g_strdup(out_tmpl));
    g_ptr_array_add(argv, g_strdup("--"));
    g_ptr_array_add(argv, g_strdup(job->url));
    g_ptr_array_add(argv, NULL);
    g_free(ffdir);
    g_free(out_tmpl);

    GError *err = NULL;
    GSubprocessLauncher *launcher = g_subprocess_launcher_new(
        G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_MERGE);
    g_subprocess_launcher_setenv(launcher, "PYTHONUNBUFFERED", "1", TRUE);
    job->proc = g_subprocess_launcher_spawnv(launcher, (const char *const *)argv->pdata, &err);
    g_object_unref(launcher);
    g_ptr_array_free(argv, TRUE);
    if (!job->proc) {
        char *msg = g_strdup_printf("Could not start the download engine: %s",
                                    err ? err->message : "unknown error");
        g_clear_error(&err);
        fail_job(job, msg);
        g_free(msg);
        return;
    }
    job->reader_eof = FALSE; job->proc_done = FALSE; job->proc_exit = -1;
    attach_pipe_watch(job);
    job->state = JOB_DOWNLOADING;
    set_detail(job, "Downloading");
    job->percent = -1;
    if (!g_gui) printf("[fastdlp] job %d downloading %s\n", job->id, job->url);
    update_job_ui(job);
    /* pipe watch delivers lines live */
    g_subprocess_wait_async(job->proc, NULL, on_proc_wait, job);
}

/* ------------------------------------------------------------------ */
/* Stage 2: conversion with FFmpeg                                    */
/* ------------------------------------------------------------------ */
typedef struct {
    char *venc_exec;
    char *aenc_exec;
    char *hw;
    char *encoder_label;
    gboolean need_probe;
} ConvertPlan;

static void plan_convert(Job *job, ConvertPlan *plan)
{
    Settings *s = &job->snap;
    memset(plan, 0, sizeof(*plan));
    const char *venc = s->venc;
    const char *aenc = s->aenc;
    plan->aenc_exec = g_strdup(aenc ? aenc : "");

    if (s->audio_only || enc_is_none(venc)) {
        plan->venc_exec = g_strdup("");
        plan->encoder_label = g_strdup_printf("%s audio", codec_display(aenc));
        return;
    }
    if (enc_is_copy(venc)) {
        plan->venc_exec = g_strdup("copy");
        plan->encoder_label = g_strdup("Stream copy");
        if (!enc_is_copy(aenc) && !enc_is_none(aenc)) {
            plan->encoder_label = g_strdup_printf("Stream copy video + %s audio", codec_display(aenc));
        }
        return;
    }

    const char *sw = software_equiv(venc);
    const char *hw_enc = NULL;
    const char *hw_name = NULL;
    gboolean want_probe = FALSE;

    if (job->force_software || s->accel == ACCEL_CPU) {
        plan->venc_exec = g_strdup(sw);
        plan->encoder_label = g_strdup_printf("%s / software", codec_display(sw));
        return;
    }
    if (s->accel == ACCEL_VAAPI) {
        hw_enc = vaapi_equiv(venc);
        hw_name = "VA-API";
        if (!hw_enc) hw_enc = vaapi_equiv(sw);
    } else if (s->accel == ACCEL_NVENC) {
        hw_enc = nvenc_equiv(venc);
        hw_name = "NVENC";
        if (!hw_enc) hw_enc = nvenc_equiv(sw);
    } else { /* AUTO */
        if (g_hw_vaapi < 0) want_probe = TRUE;
        else if (g_hw_vaapi > 0 && vaapi_equiv(venc)) { hw_enc = vaapi_equiv(venc); hw_name = "VA-API"; }
        else if (g_hw_nvenc < 0) want_probe = TRUE;
        else if (g_hw_nvenc > 0 && nvenc_equiv(venc)) { hw_enc = nvenc_equiv(venc); hw_name = "NVENC"; }
    }
    if (want_probe && !hw_enc) {
        plan->need_probe = TRUE;
        plan->venc_exec = g_strdup(sw);
        plan->encoder_label = g_strdup_printf("%s", codec_display(sw));
        return;
    }
    if (hw_enc) {
        plan->venc_exec = g_strdup(hw_enc);
        plan->hw = g_strdup(hw_name);
        plan->encoder_label = g_strdup_printf("%s / %s", codec_display(hw_enc), hw_name);
    } else {
        plan->venc_exec = g_strdup(sw);
        plan->encoder_label = g_strdup_printf("%s / software", codec_display(sw));
    }
}

static void convert_plan_clear(ConvertPlan *p)
{
    g_free(p->venc_exec); g_free(p->aenc_exec); g_free(p->hw); g_free(p->encoder_label);
    memset(p, 0, sizeof(*p));
}

static void convert_maybe_advance(Job *job)
{
    if (!job->reader_eof || !job->proc_done) return;
    if (job->proc) g_clear_object(&job->proc);
    if (job->cancelled) { finalize_cancelled(job); return; }
    if (job->proc_exit != 0) {
        if (job->hw_used && !job->hw_retried) {
            job->hw_retried = TRUE;
            job->force_software = TRUE;
            char *why = concise_reason(job, "hardware encode failed");
            g_free(job->fallback_reason);
            job->fallback_reason = g_strdup_printf(
                "%s hardware encoding failed (%s). Retried once with software encoding.",
                job->hw_used, why);
            g_free(why);
            g_free(job->last_error_line); job->last_error_line = NULL;
            printf("[fastdlp] job %d fallback: %s\n", job->id, job->fallback_reason);
            if (job->convert_tmp_path) { g_unlink(job->convert_tmp_path); }
            job->percent = -1; job->duration_us = 0;
            set_detail(job, "Converting · software fallback");
            job->state = JOB_CONVERTING;
            start_convert(job);
            return;
        }
        char *msg = g_strdup_printf("Conversion failed (exit %d)", job->proc_exit);
        fail_job(job, msg);
        g_free(msg);
        return;
    }
    if (!job->convert_tmp_path || !g_file_test(job->convert_tmp_path, G_FILE_TEST_EXISTS)) {
        fail_job(job, "Conversion produced no output file.");
        return;
    }
    job->state = JOB_VERIFYING;
    job->percent = -1;
    set_detail(job, "Verifying");
    update_job_ui(job);
    verify_and_finish(job, job->convert_tmp_path);
}

static void append_video_quality(GPtrArray *argv, const Settings *s, const char *enc)
{
    #define OPT(x) g_ptr_array_add(argv, g_strdup(x))
    int q = CLAMP(s->quality, 0, 2);
    const char *avc[] = { "16", "20", "23" };
    const char *hevc[] = { "18", "22", "26" };
    const char *vp[] = { "20", "28", "34" };
    gboolean x264 = streq0(enc, "libx264"), x265 = streq0(enc, "libx265");
    gboolean vpx = streq0(enc, "libvpx") || streq0(enc, "libvpx-vp9");
    gboolean av1 = streq0(enc, "libaom-av1");
    if (x264 || x265) { OPT("-preset"); OPT("medium"); }
    if (vpx) { OPT("-deadline"); OPT("good"); OPT("-cpu-used"); OPT("2"); }
    if (av1) { OPT("-cpu-used"); OPT("4"); }
    if (strstr(enc, "_nvenc")) { OPT("-preset"); OPT("p6"); }
    if (s->video_kbps > 0) {
        OPT("-b:v"); g_ptr_array_add(argv, g_strdup_printf("%dk", s->video_kbps));
    } else if (x264 || x265 || vpx || av1) {
        OPT("-crf"); OPT(x264 ? avc[q] : x265 ? hevc[q] : vp[q]);
        if (vpx || av1) { OPT("-b:v"); OPT("0"); }
    } else if (strstr(enc, "_vaapi")) {
        OPT("-rc_mode"); OPT("CQP"); OPT("-qp"); OPT(avc[q]);
    } else if (strstr(enc, "_nvenc")) {
        OPT("-rc"); OPT("vbr"); OPT("-cq"); OPT(avc[q]); OPT("-b:v"); OPT("0");
    }
    #undef OPT
}

static void append_audio_quality(GPtrArray *argv, const Settings *s, const char *enc)
{
    /* Lossless and PCM encoders do not have a target lossy bitrate. */
    if (streq0(enc, "flac") || streq0(enc, "alac") || g_str_has_prefix(enc, "pcm_")) return;
    int kbps = s->audio_kbps;
    if (!kbps) {
        const int defaults[] = { 320, 256, 192 };
        kbps = defaults[CLAMP(s->quality, 0, 2)];
        if (strstr(enc, "opus")) kbps = MIN(kbps, 256);
    }
    g_ptr_array_add(argv, g_strdup("-b:a"));
    g_ptr_array_add(argv, g_strdup_printf("%dk", kbps));
}

static void start_convert_real(Job *job, ConvertPlan *plan)
{
    Settings *s = &job->snap;
    char *srcbase = g_strdup(path_basename(job->downloaded_path));
    char *srcstem = stem_of(srcbase);
    const char *ext = muxer_to_ext(s->muxer, s->ext, s->audio_only);
    if (enc_is_copy(plan->venc_exec) && (!s->muxer || !*s->muxer))
        ext = ext_of(srcbase);
    char *outname = g_strdup_printf("%s.converted.%s", srcstem, ext);
    g_free(job->final_name);
    job->final_name = g_strdup_printf("%s.%s", srcstem, ext);
    job->convert_tmp_path = g_build_path("/", job->tmpdir, outname, NULL);
    g_free(srcbase); g_free(srcstem);

    g_free(job->encoder_used);
    job->encoder_used = g_strdup(plan->encoder_label);
    g_free(job->hw_used);
    job->hw_used = plan->hw ? g_strdup(plan->hw) : NULL;

    GPtrArray *argv = g_ptr_array_new_with_free_func(g_free);
    #define ADD(x) g_ptr_array_add(argv, g_strdup(x))
    ADD(g_ffmpeg); ADD("-hide_banner"); ADD("-loglevel"); ADD("info");
    ADD("-nostdin"); ADD("-y"); ADD("-progress"); ADD("pipe:1");
    gboolean use_vaapi = plan->hw && strcmp(plan->hw, "VA-API") == 0;
    if (use_vaapi) {
        const char *dev = "/dev/dri/renderD128";
        if (!g_file_test(dev, G_FILE_TEST_EXISTS)) dev = "/dev/dri/renderD129";
        ADD("-vaapi_device"); ADD(dev);
    }
    ADD("-i"); ADD(job->downloaded_path);
    if (s->audio_only || enc_is_none(plan->venc_exec)) {
        ADD("-vn");
    } else if (use_vaapi) {
        ADD("-vf"); ADD("format=nv12,hwupload");
    }
    if (!s->audio_only && !enc_is_none(plan->venc_exec)) {
        if (enc_is_copy(plan->venc_exec)) {
            ADD("-c:v"); ADD("copy");
        } else {
            ADD("-c:v"); ADD(plan->venc_exec);
            append_video_quality(argv, s, plan->venc_exec);
        }
    }
    if (enc_is_none(plan->aenc_exec)) {
        ADD("-an");
    } else if (enc_is_copy(plan->aenc_exec)) {
        ADD("-c:a"); ADD("copy");
    } else {
        ADD("-c:a"); ADD(plan->aenc_exec);
        append_audio_quality(argv, s, plan->aenc_exec);
    }
    if (s->muxer && *s->muxer) { ADD("-f"); ADD(s->muxer); }
    if (streq0(s->muxer, "mp4")) { ADD("-movflags"); ADD("+faststart"); }
    ADD(job->convert_tmp_path);
    g_ptr_array_add(argv, NULL);
    #undef ADD

    GError *err = NULL;
    GSubprocessLauncher *launcher = g_subprocess_launcher_new(
        G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_MERGE);
    job->proc = g_subprocess_launcher_spawnv(launcher, (const char *const *)argv->pdata, &err);
    g_object_unref(launcher);
    g_ptr_array_free(argv, TRUE);
    if (!job->proc) {
        char *msg = g_strdup_printf("Could not start FFmpeg: %s", err ? err->message : "unknown error");
        g_clear_error(&err);
        fail_job(job, msg);
        g_free(msg);
        return;
    }
    job->reader_eof = FALSE; job->proc_done = FALSE; job->proc_exit = -1;
    job->duration_us = 0;
    attach_pipe_watch(job);
    {
        g_free(job->convert_base);
        job->convert_base = g_strdup_printf("Converting · %s", plan->encoder_label);
        g_free(job->speed_str); job->speed_str = NULL;
        set_detail(job, job->convert_base);
    }
    if (!g_gui) printf("[fastdlp] job %d converting (%s)\n", job->id, plan->encoder_label);
    update_job_ui(job);
    /* pipe watch delivers lines live */
    g_subprocess_wait_async(job->proc, NULL, on_proc_wait, job);
    g_free(outname);
}

static void start_convert(Job *job)
{
    if (job->cancelled) { finalize_cancelled(job); return; }
    ConvertPlan plan;
    plan_convert(job, &plan);
    if (plan.need_probe) {
        job->awaiting_probe = TRUE;
        set_detail(job, "Converting · checking hardware acceleration…");
        update_job_ui(job);
        launch_hardware_probes();
        convert_plan_clear(&plan);
        return;
    }
    start_convert_real(job, &plan);
    convert_plan_clear(&plan);
}

/* ------------------------------------------------------------------ */
/* Stage 3: verify with ffprobe, then move into destination          */
/* ------------------------------------------------------------------ */
static void on_verify_done(GObject *source, GAsyncResult *result, gpointer data)
{
    Job *job = (Job *)data;
    GSubprocess *proc = G_SUBPROCESS(source);
    GBytes *outb = NULL, *errb = NULL;
    GError *err = NULL;
    gboolean ok = g_subprocess_communicate_finish(proc, result, &outb, &errb, &err);
    char *out = bytes_to_string(outb);
    char *errstr = bytes_to_string(errb);
    if (outb) g_bytes_unref(outb);
    if (errb) g_bytes_unref(errb);
    g_clear_error(&err);
    int status = ok && g_subprocess_get_if_exited(proc) ? g_subprocess_get_exit_status(proc) : -1;
    g_clear_object(&job->proc);
    if (job->cancelled) { finalize_cancelled(job); g_free(out); g_free(errstr); return; }
    /* ffprobe lists stream types, independent of the specific codec. */
    char *trimmed = out ? trim_dup(out) : NULL;
    /* codec_type works for every codec, including PCM, Vorbis, and AV1. */
    gboolean valid = status == 0 && trimmed &&
        (strstr(trimmed, "audio") || strstr(trimmed, "video"));
    g_free(trimmed);
    if (!valid) {
        job_log_append(job, errstr ? errstr : "(ffprobe produced no streams)");
        fail_job(job, "The finished file could not be verified with ffprobe; it was not moved into place.");
        g_free(out); g_free(errstr);
        return;
    }
    Settings *s = &job->snap;
    const char *candidate = job->convert_tmp_path ? job->convert_tmp_path : job->downloaded_path;
    char *base = job->final_name ? g_strdup(job->final_name)
                                 : g_strdup(path_basename(candidate));
    char *dest = unique_dest_path(s->outdir, base);
    g_free(base);
    GError *merr = NULL;
    /* link() publishes atomically without replacing an existing destination.
       Retry if another writer claimed the chosen name after our existence check. */
    int published = -1;
    for (int attempt = 0; attempt < 10000; attempt++) {
        published = link(candidate, dest);
        if (published == 0 || errno != EEXIST) break;
        g_free(dest); dest = unique_dest_path(s->outdir, job->final_name ? job->final_name : path_basename(candidate));
    }
    if (published != 0) {
        GFile *src = g_file_new_for_path(candidate);
        GFile *dst = g_file_new_for_path(dest);
        if (!g_file_copy(src, dst, G_FILE_COPY_NONE, NULL, NULL, NULL, &merr)) {
            char *msg = g_strdup_printf("Could not move the finished file to %s: %s",
                                        s->outdir, merr ? merr->message : "unknown error");
            g_clear_error(&merr);
            g_object_unref(src); g_object_unref(dst);
            g_free(dest);
            fail_job(job, msg);
            g_free(msg);
            g_free(out); g_free(errstr);
            return;
        }
        g_object_unref(src); g_object_unref(dst);
    }
    g_unlink(candidate);
    g_free(job->output_path);
    job->output_path = dest;
    {
        char *td = job->tmpdir;
        job->tmpdir = NULL;
        if (td) { rm_rf(td); g_free(td); }
        job->tmpdir = g_strdup("");
    }
    job->state = JOB_COMPLETED;
    job->percent = 100;
    set_detail(job, "Completed");
    if (!job->encoder_used && s->preset == PRESET_ORIGINAL)
        job->encoder_used = g_strdup("Original file (no conversion)");
    if (!g_gui)
        printf("[fastdlp] job %d COMPLETED: %s\n", job->id, job->output_path);
    g_free(out); g_free(errstr);
    on_job_terminal(job);
}

void verify_and_finish(Job *job, const char *candidate)
{
    GPtrArray *argv = g_ptr_array_new_with_free_func(g_free);
    g_ptr_array_add(argv, g_strdup(g_ffprobe));
    g_ptr_array_add(argv, g_strdup("-v"));
    g_ptr_array_add(argv, g_strdup("error"));
    g_ptr_array_add(argv, g_strdup("-show_entries"));
    g_ptr_array_add(argv, g_strdup("stream=codec_type"));
    g_ptr_array_add(argv, g_strdup("-of"));
    g_ptr_array_add(argv, g_strdup("csv=p=0"));
    g_ptr_array_add(argv, g_strdup(candidate));
    g_ptr_array_add(argv, NULL);
    GError *err = NULL;
    GSubprocess *proc = g_subprocess_newv((const char *const *)argv->pdata,
        G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE, &err);
    g_ptr_array_free(argv, TRUE);
    if (!proc) {
        char *msg = g_strdup_printf("Could not start ffprobe: %s", err ? err->message : "?");
        g_clear_error(&err);
        fail_job(job, msg);
        g_free(msg);
        return;
    }
    job->proc = proc;
    g_subprocess_communicate_async(proc, NULL, NULL, on_verify_done, job);
}

/* ------------------------------------------------------------------ */
/* Scheduler / queue operations                                       */
/* ------------------------------------------------------------------ */
static void scheduler(void)
{
    static gboolean scheduling = FALSE;
    if (!g_queue_running || scheduling) return;
    scheduling = TRUE;
    int active = count_active();
    for (GList *l = g_jobs; l && active < MAX_CONCURRENT; l = l->next) {
        Job *job = l->data;
        if (job->state == JOB_QUEUED) {
            start_download(job);
            active = count_active();
        }
    }
    scheduling = FALSE;
    update_chrome();
}

static Job *job_new(const char *url, const Settings *snap)
{
    Job *job = g_new0(Job, 1);
    job->id = ++g_job_seq;
    job->url = g_strdup(url);
    job->hostname = hostname_of(url);
    job->title = NULL;
    job->state = JOB_QUEUED;
    job->percent = -1;
    job->log = g_string_new("");
    settings_copy(&job->snap, snap);
    set_detail(job, "Queued");
    g_jobs = g_list_append(g_jobs, job);
    return job;
}

static void retry_job(Job *job)
{
    if (job_is_active(job)) return;
    cleanup_tmpdir(job);
    g_free(job->downloaded_path); job->downloaded_path = NULL;
    g_free(job->convert_tmp_path); job->convert_tmp_path = NULL;
    g_free(job->output_path); job->output_path = NULL;
    g_free(job->error); job->error = NULL;
    g_free(job->fallback_reason); job->fallback_reason = NULL;
    g_free(job->hw_used); job->hw_used = NULL;
    g_free(job->last_error_line); job->last_error_line = NULL;
    g_free(job->completed_detail); job->completed_detail = NULL;
    g_clear_pointer(&job->encoder_used, g_free);
    g_clear_pointer(&job->final_name, g_free);
    g_free(job->speed_str); job->speed_str = NULL;
    g_free(job->convert_base); job->convert_base = NULL;
    if (job->log) g_string_truncate(job->log, 0);
    job->cancelled = FALSE;
    job->hw_retried = FALSE;
    job->force_software = FALSE;
    job->awaiting_probe = FALSE;
    job->percent = -1;
    job->duration_us = 0;
    job->state = JOB_QUEUED;
    set_detail(job, "Queued");
    g_queue_running = TRUE;
    update_job_ui(job);
    update_chrome();
    scheduler();
}

static void job_free(Job *job)
{
    if (job->kill_id) g_source_remove(job->kill_id);
    if (job->io_id) g_source_remove(job->io_id);
    g_clear_object(&job->proc);
    settings_clear(&job->snap);
    g_free(job->url); g_free(job->hostname); g_free(job->title);
    g_free(job->detail); g_free(job->error); g_free(job->output_path);
    g_free(job->downloaded_path); g_free(job->convert_tmp_path);
    g_free(job->final_name); g_free(job->tmpdir); g_free(job->encoder_used);
    g_free(job->fallback_reason); g_free(job->hw_used); g_free(job->last_error_line);
    g_free(job->speed_str); g_free(job->convert_base); g_free(job->completed_detail);
    if (job->linebuf) g_string_free(job->linebuf, TRUE);
    if (job->log) g_string_free(job->log, TRUE);
    g_free(job);
}

static void clear_finished(GtkButton *button, gpointer data)
{
    (void)button; (void)data;
    for (GList *l = g_jobs, *next; l; l = next) {
        next = l->next;
        Job *job = l->data;
        if (!job_is_terminal(job)) continue;
        gtk_list_box_remove(GTK_LIST_BOX(g_queue_listbox), job->row);
        g_jobs = g_list_delete_link(g_jobs, l);
        job_free(job);
    }
    update_chrome();
    malloc_trim(0);
}

/* ------------------------------------------------------------------ */
/* GUI: CSS                                                           */
/* ------------------------------------------------------------------ */
static const char *APP_CSS =
    "window.fastdlp-window { background: #101010; color: #F0EEEB; font-family: sans-serif; font-size: 14px; }"
    "headerbar.fastdlp-header { background: #151515; color: #F0EEEB; min-height: 48px; border-bottom: 1px solid #303030; box-shadow: none; }"
    "headerbar.fastdlp-header label.fastdlp-title { font-size: 17px; font-weight: 650; color: #F0EEEB; }"
    "headerbar.fastdlp-header image.fastdlp-header-icon { color: #FF914D; -gtk-icon-size: 20px; }"
    ".fastdlp-page { margin: 0 24px; }"
    ".fastdlp-page.narrow { margin: 0 16px; }"
    "label.fastdlp-heading { font-size: 18px; font-weight: 600; color: #F0EEEB; margin-top: 14px; margin-bottom: 8px; }"
    "label.fastdlp-heading.inline { margin-top: 0; margin-bottom: 0; }"
    "label.fastdlp-muted { color: #B2AEA9; font-size: 13px; }"
    "label.fastdlp-faint { color: #93908C; font-size: 12px; }"
    "label.fastdlp-field-label { color: #B2AEA9; font-size: 12px; font-weight: 500; margin-bottom: 5px; }"
    "label.fastdlp-validation { color: #B2AEA9; font-size: 13px; }"
    "label.fastdlp-compat { color: #FF914D; font-size: 13px; margin-top: 6px; }"
    "label.fastdlp-placeholder { color: #93908C; font-size: 13px; }"
    "textview.fastdlp-editor text { background: #0C0C0C; color: #F0EEEB; font-family: monospace; font-size: 13px; }"
    "textview.fastdlp-editor { background: #0C0C0C; border: 1px solid #303030; border-radius: 8px; }"
    ".fastdlp-sep { background: #303030; min-height: 1px; }"
    "button.fastdlp-btn { background: #191919; color: #F0EEEB; border: 1px solid #3A3A3A; border-radius: 8px; padding: 0 14px; min-height: 32px; font-size: 13px; font-weight: 600; }"
    "button.fastdlp-btn:hover { background: #202020; }"
    "button.fastdlp-btn:disabled { color: #77736E; border-color: #292929; background: #151515; }"
    "button.fastdlp-primary { background: #FF914D; color: #101010; border: 1px solid #FF914D; border-radius: 8px; padding: 0 20px; min-height: 36px; font-weight: 600; font-size: 14px; }"
    "button.fastdlp-primary:hover { background: #FFA266; }"
    "button.fastdlp-primary:disabled { background: #3A3A3A; border-color: #3A3A3A; color: #93908C; }"
    "button.fastdlp-running { background: #6B422C; color: #F4BC96; border: 1px solid #6B422C; border-radius: 8px; padding: 0 20px; min-height: 36px; font-weight: 600; font-size: 14px; }"
    "button.fastdlp-running spinner { color: #F4BC96; }"
    "button.fastdlp-row-action { background: #191919; color: #F0EEEB; border: 1px solid #3A3A3A; border-radius: 8px; padding: 0 12px; min-height: 30px; min-width: 96px; font-size: 13px; font-weight: 600; }"
    "button.fastdlp-row-action:hover { background: #202020; }"
    "box.fastdlp-path-box { background: #191919; border: 1px solid #383838; border-radius: 8px; min-height: 36px; }"
    "button.fastdlp-flat-icon { background: transparent; border: none; box-shadow: none; color: #B2AEA9; padding: 6px 8px; }"
    "button.fastdlp-flat-icon:hover { color: #F0EEEB; }"
    "button.fastdlp-chevron { background: transparent; border: none; box-shadow: none; color: #93908C; padding: 4px; min-height: 24px; min-width: 24px; }"
    "button.fastdlp-chevron:hover { color: #F0EEEB; }"
    "separator.fastdlp-vsep { background: #383838; min-width: 1px; margin: 6px 0; }"
    "dropdown.fastdlp-drop > button { background: #191919; color: #F0EEEB; border: 1px solid #383838; border-radius: 8px; min-height: 34px; padding: 0 10px; }"
    "dropdown.fastdlp-drop-lg > button { min-height: 36px; }"
    "dropdown.fastdlp-drop > button:hover { background: #202020; }"
    "dropdown.fastdlp-drop > button arrow { color: #93908C; }"
    "dropdown.fastdlp-drop > button:focus { outline: 2px solid #F2CB67; outline-offset: 1px; }"
    "dropdown.fastdlp-drop > button:checked { background: #262217; border-color: #B89A4B; }"
    "dropdown.fastdlp-drop > button:checked arrow { color: #F2CB67; }"
    "dropdown.fastdlp-drop > button label:selected { background: transparent; color: #F0EEEB; }"
    "tooltip.background { background: #222019; color: #F2D88B; border: 1px solid #655631; border-radius: 8px; padding: 8px 12px; box-shadow: none; }"
    "tooltip label { color: #F2D88B; background: transparent; font-size: 12px; font-weight: 400; padding: 0; }"
    /* Override the desktop theme's blue selection in the closed control and menu. */
    "dropdown.fastdlp-drop :selected, dropdown.fastdlp-drop selection { background: #F2CB67; color: #17140B; }"
    "dropdown.fastdlp-drop :selected label { color: #17140B; }"
    /* The collapsed display uses a selected list-item too. Keep its nested
       theme backgrounds transparent so focus is drawn around the whole button. */
    "dropdown.fastdlp-drop > button *, dropdown.fastdlp-drop > button *:selected { background: transparent; background-image: none; box-shadow: none; }"
    "dropdown.fastdlp-drop > button *:selected, dropdown.fastdlp-drop > button *:selected label { color: #F0EEEB; }"
    "dropdown.fastdlp-drop > button:focus-within { outline: 2px solid #F2CB67; outline-offset: 1px; }"
    "dropdown.fastdlp-drop > button selection { background: #F2CB67; color: #17140B; border-radius: 4px; }"
    "dropdown.fastdlp-drop popover contents { background: #1B1B19; border: 1px solid #51472D; border-radius: 12px; padding: 6px; }"
    "dropdown.fastdlp-drop popover listview { background: transparent; padding: 2px; }"
    "dropdown.fastdlp-drop popover listview row { border-radius: 6px; padding: 7px 10px; margin: 2px 0; min-height: 22px; }"
    "dropdown.fastdlp-drop popover listview row:hover { background: #353022; }"
    "dropdown.fastdlp-drop popover listview row:selected, dropdown.fastdlp-drop popover listview row:selected:hover { background: #F2CB67; color: #17140B; }"
    "dropdown.fastdlp-drop popover listview row:selected label { color: #17140B; }"
    "dropdown.fastdlp-drop popover listview row:focus { outline: 1px solid #F2CB67; outline-offset: -1px; }"
    "button.fastdlp-adv-btn { background: #191919; color: #F0EEEB; border: 1px solid #383838; border-radius: 8px; min-height: 36px; padding: 0 12px; font-size: 13px; font-weight: 600; }"
    "button.fastdlp-adv-btn:hover { background: #202020; }"
    ".fastdlp-footer { background: #151515; border-top: 1px solid #303030; padding: 11px 24px; }"
    ".fastdlp-footer.narrow { padding: 11px 16px; }"
    "list.fastdlp-queue { background: transparent; }"
    "list.fastdlp-queue > row { background: transparent; border-bottom: 1px solid #303030; padding: 0; }"
    "list.fastdlp-queue > row:hover { background: #191919; }"
    "list.fastdlp-queue > row:selected { background: transparent; }"
    "label.fastdlp-media-title { color: #F0EEEB; font-size: 15px; font-weight: 600; }"
    "label.fastdlp-media-detail { color: #B2AEA9; font-size: 12px; }"
    "label.fastdlp-media-detail.error { color: #F08080; }"
    "label.fastdlp-pct { color: #FF914D; font-size: 12px; font-weight: 600; font-variant-numeric: tabular-nums; min-width: 44px; }"
    "label.fastdlp-details-text { color: #B2AEA9; font-size: 12px; }"
    "image.fastdlp-icon-active { color: #FF914D; }"
    "image.fastdlp-icon-queued { color: #93908C; }"
    "image.fastdlp-icon-done { color: #8DCB9B; }"
    "image.fastdlp-icon-error { color: #F08080; }"
    "image.fastdlp-icon-cancelled { color: #93908C; }"
    "progressbar.fastdlp-bar trough { background: #303030; min-height: 4px; border-radius: 2px; }"
    "progressbar.fastdlp-bar progress { background: #FF914D; min-height: 4px; border-radius: 2px; }"
    ":focus { outline: 2px solid #FF914D; outline-offset: 1px; }"
    "menupopup, popover contents { background: #191919; color: #F0EEEB; border: 1px solid #303030; }"
    "popover contents listview, popover contents modelbutton { color: #F0EEEB; }"
    "popover contents label { color: #F0EEEB; }"
    ".fastdlp-num { font-variant-numeric: tabular-nums; }";

/* ------------------------------------------------------------------ */
/* GUI: dropdown / settings sync                                      */
/* ------------------------------------------------------------------ */
static char *dropdown_get_value(GtkWidget *drop, GPtrArray *values)
{
    if (!drop || !values) return g_strdup("");
    guint sel = gtk_drop_down_get_selected(GTK_DROP_DOWN(drop));
    if (sel >= values->len) return g_strdup("");
    return g_strdup((const char *)g_ptr_array_index(values, sel));
}

static void dropdown_set_by_value(GtkWidget *drop, GPtrArray *values, const char *value)
{
    if (!drop || !values) return;
    for (guint i = 0; i < values->len; i++) {
        if (strcmp((const char *)g_ptr_array_index(values, i), value ? value : "") == 0) {
            gtk_drop_down_set_selected(GTK_DROP_DOWN(drop), i);
            return;
        }
    }
}

static const char *accel_value_str(Accel a)
{
    switch (a) {
        case ACCEL_VAAPI: return "vaapi";
        case ACCEL_NVENC: return "nvenc";
        case ACCEL_CPU: return "cpu";
        default: return "auto";
    }
}

/* Show the full value only when the compact control actually truncates it. */
static gboolean dropdown_label_tooltip(GtkWidget *label, int x, int y,
                                       gboolean keyboard, GtkTooltip *tooltip, gpointer data)
{
    (void)x; (void)y; (void)keyboard; (void)data;
    if (!pango_layout_is_ellipsized(gtk_label_get_layout(GTK_LABEL(label)))) return FALSE;
    gtk_tooltip_set_text(tooltip, gtk_label_get_text(GTK_LABEL(label)));
    return TRUE;
}

static void dropdown_label_setup(GtkSignalListItemFactory *factory, GtkListItem *item, gpointer data)
{
    (void)factory; (void)data;
    GtkWidget *label = gtk_label_new(NULL);
    gtk_label_set_xalign(GTK_LABEL(label), 0);
    gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_END);
    gtk_label_set_selectable(GTK_LABEL(label), FALSE);
    gtk_widget_set_has_tooltip(label, TRUE);
    g_signal_connect(label, "query-tooltip", G_CALLBACK(dropdown_label_tooltip), NULL);
    gtk_list_item_set_child(item, label);
}

static void dropdown_label_bind(GtkSignalListItemFactory *factory, GtkListItem *item, gpointer data)
{
    (void)factory; (void)data;
    GtkStringObject *value = GTK_STRING_OBJECT(gtk_list_item_get_item(item));
    GtkWidget *label = gtk_list_item_get_child(item);
    const char *text = gtk_string_object_get_string(value);
    gtk_label_set_text(GTK_LABEL(label), text);

}

static void compact_dropdown(GtkWidget *dropdown)
{
    GtkListItemFactory *factory = gtk_signal_list_item_factory_new();
    g_signal_connect(factory, "setup", G_CALLBACK(dropdown_label_setup), NULL);
    g_signal_connect(factory, "bind", G_CALLBACK(dropdown_label_bind), NULL);
    gtk_drop_down_set_factory(GTK_DROP_DOWN(dropdown), factory);
    g_object_unref(factory);
}

static GtkWidget *make_dropdown_from_array(GPtrArray *arr)
{
    GtkStringList *model = gtk_string_list_new(NULL);
    for (guint i = 0; arr && i < arr->len; i++)
        gtk_string_list_append(model, (const char *)g_ptr_array_index(arr, i));
    GtkWidget *drop = gtk_drop_down_new(G_LIST_MODEL(model), NULL);
    compact_dropdown(drop);
    gtk_widget_add_css_class(drop, "fastdlp-drop");
    gtk_widget_set_hexpand(drop, TRUE);
    return drop;
}

static void refresh_compat_label(void)
{
    if (!g_gui || !g_compat_label) return;
    char *err = validate_settings(&g_cur);
    gtk_label_set_text(GTK_LABEL(g_compat_label), err ? err : "");
    gtk_widget_set_visible(g_compat_label, err != NULL);
    g_free(err);
}

static void sync_advanced_dropdowns_from_settings(void)
{
    g_syncing_ui = TRUE;
    dropdown_set_by_value(g_muxer_dropdown, g_muxer_values, g_cur.muxer ? g_cur.muxer : "");
    dropdown_set_by_value(g_venc_dropdown, g_venc_values, g_cur.venc ? g_cur.venc : "");
    dropdown_set_by_value(g_aenc_dropdown, g_aenc_values, g_cur.aenc ? g_cur.aenc : "");
    dropdown_set_by_value(g_accel_dropdown, g_accel_values, accel_value_str(g_cur.accel));
    g_syncing_ui = FALSE;
}

static void sync_settings_from_dropdowns(void)
{
    g_free(g_cur.muxer); g_cur.muxer = dropdown_get_value(g_muxer_dropdown, g_muxer_values);
    g_free(g_cur.venc); g_cur.venc = dropdown_get_value(g_venc_dropdown, g_venc_values);
    g_free(g_cur.aenc); g_cur.aenc = dropdown_get_value(g_aenc_dropdown, g_aenc_values);
    char *acc = dropdown_get_value(g_accel_dropdown, g_accel_values);
    if (strcmp(acc, "vaapi") == 0) g_cur.accel = ACCEL_VAAPI;
    else if (strcmp(acc, "nvenc") == 0) g_cur.accel = ACCEL_NVENC;
    else if (strcmp(acc, "cpu") == 0) g_cur.accel = ACCEL_CPU;
    else g_cur.accel = ACCEL_AUTO;
    g_free(acc);
    g_cur.preset = PRESET_CUSTOM;
    g_free(g_cur.ext); g_cur.ext = NULL;
    for (int i = 0; i < PRESET_COPY + 1; i++) {
        const PresetDef *d = &PRESETS[i];
        if (streq0(g_cur.muxer, d->muxer) && streq0(g_cur.venc, d->venc) &&
            streq0(g_cur.aenc, d->aenc) && (i != PRESET_COPY || d->muxer[0] == 0)) {
            if (i == PRESET_AAC && !streq0(g_cur.muxer, "mp4")) continue;
            g_cur.preset = (Preset)i;
            g_free(g_cur.ext); g_cur.ext = g_strdup(d->ext);
            g_cur.audio_only = d->audio_only;
            break;
        }
    }
    if (g_cur.preset == PRESET_CUSTOM) {
        g_free(g_cur.ext); g_cur.ext = g_strdup("");
        g_cur.audio_only = is_audio_muxer(g_cur.muxer) || enc_is_none(g_cur.venc);
    }
}

static void refresh_quality_controls(void)
{
    if (!g_quality_drops[0]) return;
    gboolean convert = g_cur.preset != PRESET_ORIGINAL;
    gboolean video = convert && !g_cur.audio_only && !enc_is_none(g_cur.venc) && !enc_is_copy(g_cur.venc);
    gboolean audio = convert && !enc_is_none(g_cur.aenc) && !enc_is_copy(g_cur.aenc);
    gboolean lossy_audio = audio && !streq0(g_cur.aenc, "flac") && !streq0(g_cur.aenc, "alac") && !g_str_has_prefix(g_cur.aenc, "pcm_");
    gtk_widget_set_sensitive(g_quality_drops[0], !g_cur.audio_only);
    gtk_widget_set_sensitive(g_quality_drops[1], (video && !g_cur.video_kbps) || (lossy_audio && !g_cur.audio_kbps));
    gtk_widget_set_sensitive(g_quality_drops[2], video);
    gtk_widget_set_sensitive(g_quality_drops[3], lossy_audio);
}

static void on_quality_changed(GtkDropDown *drop, GParamSpec *pspec, gpointer data)
{
    (void)drop; (void)pspec; (void)data;
    if (g_syncing_ui) return;
    g_cur.max_height = RES_VALUES[gtk_drop_down_get_selected(GTK_DROP_DOWN(g_quality_drops[0]))];
    g_cur.quality = gtk_drop_down_get_selected(GTK_DROP_DOWN(g_quality_drops[1]));
    g_cur.video_kbps = VIDEO_KBPS[gtk_drop_down_get_selected(GTK_DROP_DOWN(g_quality_drops[2]))];
    g_cur.audio_kbps = AUDIO_KBPS[gtk_drop_down_get_selected(GTK_DROP_DOWN(g_quality_drops[3]))];
    refresh_quality_controls();
}

static void on_format_changed(GtkDropDown *drop, gpointer user_data)
{
    (void)user_data;
    if (g_syncing_ui) return;
    guint sel = gtk_drop_down_get_selected(drop);
    if (sel >= N_PRESETS) return;
    settings_apply_preset(&g_cur, (Preset)sel);
    sync_advanced_dropdowns_from_settings();
    refresh_compat_label();
    refresh_quality_controls();
}

static void on_advanced_changed(void)
{
    if (g_syncing_ui) return;
    sync_settings_from_dropdowns();
    g_syncing_ui = TRUE;
    if (g_format_dropdown)
        gtk_drop_down_set_selected(GTK_DROP_DOWN(g_format_dropdown), g_cur.preset);
    g_syncing_ui = FALSE;
    refresh_compat_label();
    refresh_quality_controls();
}

static void set_start_button_mode(gboolean running_mode)
{
    static int last_mode = -1;
    int mode = running_mode ? 1 : 0;
    if (mode == last_mode) return;
    last_mode = mode;
    if (!g_start_btn) return;
    if (running_mode) {
        gtk_widget_remove_css_class(g_start_btn, "fastdlp-primary");
        gtk_widget_add_css_class(g_start_btn, "fastdlp-running");
        GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 9);
        GtkWidget *spinner = gtk_spinner_new();
        gtk_spinner_set_spinning(GTK_SPINNER(spinner), TRUE);
        gtk_box_append(GTK_BOX(box), spinner);
        gtk_box_append(GTK_BOX(box), gtk_label_new("Running\u2026"));
        gtk_button_set_child(GTK_BUTTON(g_start_btn), box);
        gtk_widget_set_sensitive(g_start_btn, FALSE);
    } else {
        gtk_widget_remove_css_class(g_start_btn, "fastdlp-running");
        gtk_widget_add_css_class(g_start_btn, "fastdlp-primary");
        gtk_button_set_child(GTK_BUTTON(g_start_btn), gtk_label_new("Start queue"));
    }
}

static void update_chrome(void)
{
    if (!g_gui) return;
    int running = 0, queued = 0, completed = 0, failed = 0, total = 0, cancelled = 0;
    for (GList *l = g_jobs; l; l = l->next) {
        Job *j = l->data;
        if (j->state == JOB_CANCELLED) cancelled++;
        total++;
        if (job_is_active(j)) running++;
        else if (j->state == JOB_QUEUED) queued++;
        else if (j->state == JOB_COMPLETED) completed++;
        else if (j->state == JOB_FAILED) failed++;
    }
    if (g_apply_btn) gtk_widget_set_visible(g_apply_btn, queued > 0);
    if (g_clear_btn) gtk_widget_set_sensitive(g_clear_btn, completed + failed + cancelled > 0);
    if (g_queue_count_label) {
        char *t = total ? g_strdup_printf("%d %s", total, total == 1 ? "item" : "items") : g_strdup("");
        gtk_label_set_text(GTK_LABEL(g_queue_count_label), t);
        g_free(t);
    }
    if (g_queue_active_label) {
        char *t = running ? g_strdup_printf("%d active", running) : g_strdup("");
        gtk_label_set_text(GTK_LABEL(g_queue_active_label), t);
        g_free(t);
    }
    if (g_footer_summary) {
        GString *markup = g_string_new("");
        if (running) {
            g_string_append_printf(markup,
                "<span foreground=\"#F0EEEB\" weight=\"600\">%d running</span>", running);
        }
        GString *r = g_string_new("");
        if (queued) g_string_append_printf(r, "%d queued", queued);
        if (completed) g_string_append_printf(r, "%s%d completed", r->len ? "  \u00b7  " : "", completed);
        if (cancelled) g_string_append_printf(r, "%s%d cancelled", r->len ? "  ·  " : "", cancelled);
        if (failed) g_string_append_printf(r, "%s%d failed", r->len ? "  \u00b7  " : "", failed);
        char *rest = g_string_free(r, FALSE);
        if (running && rest && *rest) {
            g_string_append_printf(markup,
                " <span foreground=\"#77736E\">\u00b7</span> <span foreground=\"#B2AEA9\">%s</span>", rest);
        } else if (rest && *rest) {
            g_string_append_printf(markup, "<span foreground=\"#B2AEA9\">%s</span>", rest);
        } else if (!running) {
            g_string_append(markup, "<span foreground=\"#B2AEA9\">No downloads yet</span>");
        }
        g_free(rest);
        gtk_label_set_markup(GTK_LABEL(g_footer_summary), markup->str);
        g_string_free(markup, TRUE);
    }
    if (g_start_btn) {
        if (g_queue_running) {
            set_start_button_mode(TRUE);
        } else {
            set_start_button_mode(FALSE);
            gtk_widget_set_sensitive(g_start_btn, queued > 0);
        }
    }
}

/* ------------------------------------------------------------------ */
/* GUI: queue rows                                                    */
/* ------------------------------------------------------------------ */
static const char *state_icon(JobState st)
{
    switch (st) {
        case JOB_QUEUED: return "alarm-symbolic";
        case JOB_DOWNLOADING: return "download-symbolic";
        case JOB_CONVERTING: return "system-run-symbolic";
        case JOB_VERIFYING: return "view-refresh-symbolic";
        case JOB_COMPLETED: return "checkmark-symbolic";
        case JOB_FAILED: return "dialog-error-symbolic";
        case JOB_CANCELLED: return "process-stop-symbolic";
    }
    return "alarm-symbolic";
}

static const char *state_icon_class(JobState st)
{
    switch (st) {
        case JOB_DOWNLOADING:
        case JOB_CONVERTING: return "fastdlp-icon-active";
        case JOB_COMPLETED: return "fastdlp-icon-done";
        case JOB_FAILED: return "fastdlp-icon-error";
        case JOB_CANCELLED: return "fastdlp-icon-cancelled";
        default: return "fastdlp-icon-queued";
    }
}

static void refresh_details_text(Job *job)
{
    if (!job->details_label || !gtk_widget_get_visible(job->details_box)) return;
    GString *s = g_string_new("");
    g_string_append_printf(s, "URL: %s\n", job->url);
    g_string_append_printf(s, "Format: %s\n",
        job->snap.preset < N_PRESETS ? PRESETS[job->snap.preset].label : "Custom");
    g_string_append_printf(s, "Save to: %s\n", job->snap.outdir);
    g_string_append_printf(s, "Download resolution: %s", job->snap.max_height ? "up to " : "highest available");
    if (job->snap.max_height) g_string_append_printf(s, "%dp", job->snap.max_height);
    g_string_append_printf(s, "\nConversion: preserve source resolution · %s quality\n", QUALITY_NAMES[CLAMP(job->snap.quality, 0, 2)]);
    if (job->snap.video_kbps) g_string_append_printf(s, "Video target: %d kb/s\n", job->snap.video_kbps);
    if (job->snap.audio_kbps) g_string_append_printf(s, "Audio target: %d kb/s\n", job->snap.audio_kbps);
    if (job->output_path) g_string_append_printf(s, "Output: %s\n", job->output_path);
    if (job->encoder_used) g_string_append_printf(s, "Encoder: %s\n", job->encoder_used);
    if (job->hw_used) g_string_append_printf(s, "Acceleration: %s\n", job->hw_used);
    else if (job->encoder_used && strstr(job->encoder_used, "software"))
        g_string_append_printf(s, "Acceleration: CPU (software)\n");
    if (job->fallback_reason) g_string_append_printf(s, "Fallback: %s\n", job->fallback_reason);
    if (job->error) g_string_append_printf(s, "Error: %s\n", job->error);
    if (job->log && job->log->len) {
        g_string_append(s, "Log tail:\n");
        /* last ~1200 chars */
        const char *tail = job->log->str;
        if (job->log->len > 1200) tail += job->log->len - 1200;
        const char *nl = strchr(tail, '\n');
        g_string_append(s, nl ? nl + 1 : tail);
    }
    char *valid = g_utf8_make_valid(s->str, s->len);
    gtk_label_set_text(GTK_LABEL(job->details_label), valid);
    g_free(valid);
    g_string_free(s, TRUE);
}

static void update_job_ui(Job *job)
{
    if (!g_gui || !job->row) return;
    const char *title = job->title ? job->title : job->hostname;
    gtk_label_set_text(GTK_LABEL(job->title_label), title ? title : "");

    char *detail_text = NULL;
    const char *icon = state_icon(job->state);
    gboolean is_error = FALSE;
    switch (job->state) {
        case JOB_QUEUED:
            detail_text = g_strdup_printf("Queued · %s",
                job->snap.preset < N_PRESETS ? PRESETS[job->snap.preset].label : "Custom");
            break;
        case JOB_DOWNLOADING:
        case JOB_CONVERTING:
        case JOB_VERIFYING:
            detail_text = g_strdup(job->detail ? job->detail : "");
            break;
        case JOB_COMPLETED: {
            if (!job->completed_detail) {
                const char *token = NULL;
                char *token_buf = NULL;
                if (job->snap.audio_only) token = codec_display(job->snap.aenc);
                else if (job->encoder_used) {
                    const char *slash = strstr(job->encoder_used, " /");
                    token_buf = slash ? g_strndup(job->encoder_used, (gsize)(slash - job->encoder_used))
                                      : g_strdup(job->encoder_used);
                    token = token_buf;
                } else if (job->output_path) {
                    token_buf = g_ascii_strup(ext_of(job->output_path), -1);
                    token = token_buf;
                }
                char *size_str = NULL;
                if (job->output_path) {
                    GFileInfo *info = g_file_query_info(g_file_new_for_path(job->output_path),
                        G_FILE_ATTRIBUTE_STANDARD_SIZE, G_FILE_QUERY_INFO_NONE, NULL, NULL);
                    if (info) { size_str = human_size(g_file_info_get_size(info)); g_object_unref(info); }
                }
                if (token && *token && size_str)
                    job->completed_detail = g_strdup_printf("Completed \u00b7 %s \u00b7 %s", token, size_str);
                else if (token && *token)
                    job->completed_detail = g_strdup_printf("Completed \u00b7 %s", token);
                else if (size_str)
                    job->completed_detail = g_strdup_printf("Completed \u00b7 %s", size_str);
                else
                    job->completed_detail = g_strdup("Completed");
                g_free(token_buf); g_free(size_str);
            }
            detail_text = g_strdup(job->completed_detail);
            break;
        }
        case JOB_FAILED:
            if (job->detail && g_str_has_prefix(job->detail, "Failed"))
                detail_text = g_strdup(job->detail);
            else
                detail_text = g_strdup_printf("Failed \u00b7 %s", job->detail ? job->detail : "unknown error");
            is_error = TRUE;
            break;
        case JOB_CANCELLED:
            detail_text = g_strdup("Cancelled");
            break;
    }
    gtk_label_set_text(GTK_LABEL(job->detail_label), detail_text ? detail_text : "");
    if (is_error) gtk_widget_add_css_class(job->detail_label, "error");
    else gtk_widget_remove_css_class(job->detail_label, "error");
    g_free(detail_text);
    gtk_image_set_from_icon_name(GTK_IMAGE(job->icon), icon);
    {
        static const char *icon_classes[] = {
            "fastdlp-icon-active", "fastdlp-icon-queued", "fastdlp-icon-done",
            "fastdlp-icon-error", "fastdlp-icon-cancelled", NULL
        };
        for (int i = 0; icon_classes[i]; i++)
            gtk_widget_remove_css_class(job->icon, icon_classes[i]);
        gtk_widget_add_css_class(job->icon, state_icon_class(job->state));
    }

    gboolean show_progress = job_is_active(job);
    {
        GtkWidget *prow = gtk_widget_get_parent(job->progress);
        if (prow) gtk_widget_set_visible(prow, show_progress);
    }
    if (show_progress) {
        if (job->percent >= 0) {
            gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(job->progress), job->percent / 100.0);
            char *p = g_strdup_printf("%.0f%%", job->percent);
            gtk_label_set_text(GTK_LABEL(job->pct_label), p);
            g_free(p);
        } else {
            gtk_progress_bar_pulse(GTK_PROGRESS_BAR(job->progress));
            gtk_label_set_text(GTK_LABEL(job->pct_label), "");
        }
    } else {
        gtk_label_set_text(GTK_LABEL(job->pct_label), "");
    }

    /* right-hand action: Cancel / Retry / Show with icon (per reference) */
    gtk_widget_set_visible(job->action_btn, TRUE);
    gtk_widget_set_sensitive(job->action_btn, !job->cancelled || job_is_terminal(job));
    if (job->state == JOB_FAILED || job->state == JOB_CANCELLED) {
        if (job->action_icon) gtk_image_set_from_icon_name(GTK_IMAGE(job->action_icon), "view-refresh-symbolic");
        if (job->action_label) gtk_label_set_text(GTK_LABEL(job->action_label), "Retry");
    } else if (job->state == JOB_COMPLETED) {
        if (job->action_icon) gtk_image_set_from_icon_name(GTK_IMAGE(job->action_icon), "folder-symbolic");
        if (job->action_label) gtk_label_set_text(GTK_LABEL(job->action_label), "Show");
    } else {
        if (job->action_icon) gtk_image_set_from_icon_name(GTK_IMAGE(job->action_icon), "window-close-symbolic");
        if (job->action_label) gtk_label_set_text(GTK_LABEL(job->action_label), "Cancel");
    }
    refresh_details_text(job);
}

static void on_row_action_clicked(GtkButton *btn, gpointer user_data)
{
    (void)btn;
    Job *job = (Job *)user_data;
    if (job->state == JOB_COMPLETED) {
        /* "Show": open the destination folder in the file manager */
        if (job->output_path) {
            char *dir = g_path_get_dirname(job->output_path);
            char *uri = g_filename_to_uri(dir, NULL, NULL);
            if (uri) {
                GError *err = NULL;
                g_app_info_launch_default_for_uri(uri, NULL, &err);
                g_clear_error(&err);
                g_free(uri);
            }
            g_free(dir);
        }
        return;
    }
    if (job->state == JOB_FAILED || job->state == JOB_CANCELLED) {
        retry_job(job);
    } else if (job->state == JOB_QUEUED || job_is_active(job)) {
        cancel_job(job);
        /* queued cancel finalizes synchronously */
        if (job->state == JOB_CANCELLED) { update_chrome(); }
    }
    update_job_ui(job);
}

static GtkWidget *label_new(const char *text, const char *cls)
{
    GtkWidget *l = gtk_label_new(text);
    gtk_label_set_xalign(GTK_LABEL(l), 0.0f);
    if (cls) {
        char **parts = g_strsplit(cls, " ", -1);
        for (int i = 0; parts[i]; i++) if (*parts[i]) gtk_widget_add_css_class(l, parts[i]);
        g_strfreev(parts);
    }
    return l;
}

static void on_row_chevron_toggled(GtkToggleButton *btn, gpointer user_data)
{
    (void)btn;
    Job *job = (Job *)user_data;
    gboolean expanded = gtk_toggle_button_get_active(btn);
    if (job->details_box) gtk_widget_set_visible(job->details_box, expanded);
    if (expanded) refresh_details_text(job);
    if (job->chevron_icon)
        gtk_image_set_from_icon_name(GTK_IMAGE(job->chevron_icon),
            expanded ? "go-down-symbolic" : "go-next-symbolic");
}

static void build_row(Job *job)
{
    GtkWidget *row = gtk_list_box_row_new();
    GtkWidget *vbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);

    GtkWidget *hbox = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    gtk_widget_set_margin_top(hbox, 14);
    gtk_widget_set_margin_bottom(hbox, 14);
    gtk_widget_set_margin_start(hbox, 4);

    GtkWidget *icon = gtk_image_new_from_icon_name(state_icon(job->state));
    gtk_widget_add_css_class(icon, state_icon_class(job->state));
    gtk_image_set_pixel_size(GTK_IMAGE(icon), 20);
    gtk_widget_set_valign(icon, GTK_ALIGN_START);
    gtk_widget_set_margin_top(icon, 1);
    gtk_box_append(GTK_BOX(hbox), icon);

    GtkWidget *center = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    gtk_widget_set_hexpand(center, TRUE);
    GtkWidget *title = label_new(job->title ? job->title : job->hostname, "fastdlp-media-title");
    gtk_label_set_ellipsize(GTK_LABEL(title), PANGO_ELLIPSIZE_END);
    GtkWidget *detail = label_new("", "fastdlp-media-detail");
    gtk_label_set_ellipsize(GTK_LABEL(detail), PANGO_ELLIPSIZE_END);
    GtkWidget *prow = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    gtk_widget_set_margin_top(prow, 5);
    GtkWidget *progress = gtk_progress_bar_new();
    gtk_widget_add_css_class(progress, "fastdlp-bar");
    gtk_progress_bar_set_show_text(GTK_PROGRESS_BAR(progress), FALSE);
    gtk_widget_set_hexpand(progress, TRUE);
    gtk_widget_set_valign(progress, GTK_ALIGN_CENTER);
    GtkWidget *pct = label_new("", "fastdlp-pct");
    gtk_label_set_xalign(GTK_LABEL(pct), 1.0f);
    gtk_widget_set_valign(pct, GTK_ALIGN_CENTER);
    gtk_box_append(GTK_BOX(prow), progress);
    gtk_box_append(GTK_BOX(prow), pct);
    gtk_widget_set_visible(prow, FALSE);
    gtk_box_append(GTK_BOX(center), title);
    gtk_box_append(GTK_BOX(center), detail);
    gtk_box_append(GTK_BOX(center), prow);
    gtk_box_append(GTK_BOX(hbox), center);

    GtkWidget *action = gtk_button_new();
    gtk_widget_add_css_class(action, "fastdlp-row-action");
    gtk_widget_set_valign(action, GTK_ALIGN_START);
    GtkWidget *ab = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 7);
    gtk_widget_set_halign(ab, GTK_ALIGN_CENTER);
    GtkWidget *aicon = gtk_image_new_from_icon_name("window-close-symbolic");
    gtk_image_set_pixel_size(GTK_IMAGE(aicon), 14);
    GtkWidget *alabel = gtk_label_new("Cancel");
    gtk_box_append(GTK_BOX(ab), aicon);
    gtk_box_append(GTK_BOX(ab), alabel);
    gtk_button_set_child(GTK_BUTTON(action), ab);
    g_signal_connect(action, "clicked", G_CALLBACK(on_row_action_clicked), job);
    gtk_box_append(GTK_BOX(hbox), action);

    GtkWidget *chevron = gtk_toggle_button_new();
    gtk_widget_set_tooltip_text(chevron, "Show job details");
    gtk_widget_add_css_class(chevron, "fastdlp-chevron");
    gtk_widget_set_valign(chevron, GTK_ALIGN_START);
    gtk_widget_set_margin_top(chevron, 2);
    GtkWidget *chev_icon = gtk_image_new_from_icon_name("go-next-symbolic");
    gtk_image_set_pixel_size(GTK_IMAGE(chev_icon), 15);
    gtk_button_set_child(GTK_BUTTON(chevron), chev_icon);
    g_signal_connect(chevron, "toggled", G_CALLBACK(on_row_chevron_toggled), job);
    gtk_box_append(GTK_BOX(hbox), chevron);

    gtk_box_append(GTK_BOX(vbox), hbox);

    GtkWidget *details_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_set_margin_start(details_box, 36);
    gtk_widget_set_margin_end(details_box, 12);
    gtk_widget_set_margin_bottom(details_box, 10);
    GtkWidget *dlabel = label_new("", "fastdlp-details-text");
    gtk_label_set_wrap(GTK_LABEL(dlabel), TRUE);
    gtk_label_set_wrap_mode(GTK_LABEL(dlabel), PANGO_WRAP_WORD_CHAR);
    gtk_label_set_selectable(GTK_LABEL(dlabel), TRUE);
    gtk_box_append(GTK_BOX(details_box), dlabel);
    gtk_widget_set_visible(details_box, FALSE);
    gtk_box_append(GTK_BOX(vbox), details_box);

    gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(row), vbox);

    job->row = row;
    job->icon = icon;
    job->title_label = title;
    job->detail_label = detail;
    job->pct_label = pct;
    job->progress = progress;
    job->action_btn = action;
    job->action_icon = aicon;
    job->action_label = alabel;
    job->details_box = details_box;
    job->chevron_icon = chev_icon;
    job->details_label = dlabel;

    gtk_list_box_append(GTK_LIST_BOX(g_queue_listbox), row);
    update_job_ui(job);
}

/* ------------------------------------------------------------------ */
/* Load real encoder/muxer lists from the installed FFmpeg            */
/* ------------------------------------------------------------------ */
static char *run_capture_sync(char **argv)
{
    GError *err = NULL;
    GSubprocess *p = g_subprocess_newv((const char *const *)argv,
        G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_MERGE, &err);
    if (!p) { g_clear_error(&err); return NULL; }
    GBytes *outb = NULL, *esb = NULL;
    gboolean ok = g_subprocess_communicate(p, NULL, NULL, &outb, &esb, &err);
    char *out = bytes_to_string(outb);
    char *es = bytes_to_string(esb);
    if (outb) g_bytes_unref(outb);
    if (esb) g_bytes_unref(esb);
    g_clear_error(&err);
    g_object_unref(p);
    g_free(es);
    if (!ok) { g_free(out); return NULL; }
    return out;
}

static void load_ffmpeg_lists(void)
{
    g_video_encoders = g_ptr_array_new_with_free_func(g_free);
    g_audio_encoders = g_ptr_array_new_with_free_func(g_free);
    g_muxers = g_ptr_array_new_with_free_func(g_free);
    g_ptr_array_add(g_video_encoders, g_strdup("copy"));
    g_ptr_array_add(g_audio_encoders, g_strdup("copy"));

    char *out = run_capture_sync((char *[]){ g_ffmpeg, "-hide_banner", "-encoders", NULL });
    if (out) {
        char **lines = g_strsplit(out, "\n", -1);
        for (int i = 0; lines[i]; i++) {
            char *line = lines[i];
            while (*line == ' ') line++;
            if (!*line) continue;
            char kind = line[0];
            /* second whitespace token is the name */
            char *p = line;
            while (*p && !g_ascii_isspace(*p)) p++;
            while (*p && g_ascii_isspace(*p)) p++;
            char *name_start = p;
            while (*p && !g_ascii_isspace(*p)) p++;
            if (p == name_start) continue;
            char *name = g_strndup(name_start, (gsize)(p - name_start));
            if (kind == 'V' && (line[1] == '.' || line[1] == 'F' || line[1] == 'S' ||
                                 g_ascii_isalpha(line[1]) || line[1] == ' '))
                g_ptr_array_add(g_video_encoders, name);
            else if (kind == 'A')
                g_ptr_array_add(g_audio_encoders, name);
            else
                g_free(name);
        }
        g_strfreev(lines);
        g_free(out);
    }
    if (g_video_encoders->len <= 1) {
        const char *fb[] = { "libx264", "libx265", "libvpx-vp9", "libvpx", "libaom-av1",
                             "h264_vaapi", "hevc_vaapi", "vp9_vaapi", "h264_nvenc", "hevc_nvenc", NULL };
        for (int i = 0; fb[i]; i++) g_ptr_array_add(g_video_encoders, g_strdup(fb[i]));
    }
    if (g_audio_encoders->len <= 1) {
        const char *fb[] = { "aac", "libopus", "libmp3lame", "flac", "libvorbis", NULL };
        for (int i = 0; fb[i]; i++) g_ptr_array_add(g_audio_encoders, g_strdup(fb[i]));
    }
    out = run_capture_sync((char *[]){ g_ffmpeg, "-hide_banner", "-muxers", NULL });
    if (out) {
        char **lines = g_strsplit(out, "\n", -1);
        for (int i = 0; lines[i]; i++) {
            char *line = lines[i];
            while (*line == ' ') line++;
            if (!*line || line[0] != 'E') continue;
            char *p = line;
            while (*p && !g_ascii_isspace(*p)) p++;
            while (*p && g_ascii_isspace(*p)) p++;
            char *ns = p;
            while (*p && !g_ascii_isspace(*p)) p++;
            if (p == ns) continue;
            g_ptr_array_add(g_muxers, g_strndup(ns, (gsize)(p - ns)));
        }
        g_strfreev(lines);
        g_free(out);
    }
    if (!g_muxers->len) {
        const char *fb[] = { "mp4", "matroska", "webm", "mp3", "opus", "flac", NULL };
        for (int i = 0; fb[i]; i++) g_ptr_array_add(g_muxers, g_strdup(fb[i]));
    }
    /* Friendly display labels (as in the reference UI) mapped to real
       FFmpeg names, restricted to encoders/muxers this build provides.
       Raw remaining names are appended so everything available is exposed. */
    g_muxer_displays = g_ptr_array_new_with_free_func(g_free);
    g_muxer_values = g_ptr_array_new_with_free_func(g_free);
    g_venc_displays = g_ptr_array_new_with_free_func(g_free);
    g_venc_values = g_ptr_array_new_with_free_func(g_free);
    g_aenc_displays = g_ptr_array_new_with_free_func(g_free);
    g_aenc_values = g_ptr_array_new_with_free_func(g_free);
    g_accel_values = g_ptr_array_new_with_free_func(g_free);
    {
        const char *avals[] = { "auto", "vaapi", "nvenc", "cpu", NULL };
        for (int i = 0; avals[i]; i++) g_ptr_array_add(g_accel_values, g_strdup(avals[i]));
    }
    {
        const char *cur[][2] = {
            { "Automatic / original", "" }, { "MP4", "mp4" }, { "MKV", "matroska" }, { "WebM", "webm" },
            { "MP3", "mp3" }, { "FLAC", "flac" }, { "Opus", "opus" }, { "MOV", "mov" },
            { NULL, NULL }
        };
        for (int i = 0; cur[i][0]; i++) {
            g_ptr_array_add(g_muxer_displays, g_strdup(cur[i][0]));
            g_ptr_array_add(g_muxer_values, g_strdup(cur[i][1]));
        }
        for (guint i = 0; i < g_muxers->len; i++) {
            const char *v = (const char *)g_ptr_array_index(g_muxers, i);
            gboolean seen = FALSE;
            for (guint k = 0; k < g_muxer_values->len; k++)
                if (strcmp((const char *)g_ptr_array_index(g_muxer_values, k), v) == 0) seen = TRUE;
            if (!seen) {
                g_ptr_array_add(g_muxer_displays, g_strdup(v));
                g_ptr_array_add(g_muxer_values, g_strdup(v));
            }
        }
    }
    {
        const char *cur[][2] = {
            { "H.264 (auto)", "libx264" }, { "HEVC (auto)", "libx265" },
            { "VP9 (auto)", "libvpx-vp9" }, { "VP8 (auto)", "libvpx" },
            { "AV1 (auto)", "libaom-av1" }, { "Stream copy", "copy" }, { "No video", "" },
            { NULL, NULL }
        };
        for (int i = 0; cur[i][0]; i++) {
            g_ptr_array_add(g_venc_displays, g_strdup(cur[i][0]));
            g_ptr_array_add(g_venc_values, g_strdup(cur[i][1]));
        }
        for (guint i = 0; i < g_video_encoders->len; i++) {
            const char *v = (const char *)g_ptr_array_index(g_video_encoders, i);
            gboolean seen = FALSE;
            for (guint k = 0; k < g_venc_values->len; k++)
                if (strcmp((const char *)g_ptr_array_index(g_venc_values, k), v) == 0) seen = TRUE;
            if (!seen) {
                g_ptr_array_add(g_venc_displays, g_strdup(v));
                g_ptr_array_add(g_venc_values, g_strdup(v));
            }
        }
    }
    {
        const char *cur[][2] = {
            { "AAC", "aac" }, { "Opus", "libopus" }, { "MP3", "libmp3lame" },
            { "FLAC", "flac" }, { "Vorbis", "libvorbis" },
            { "Stream copy", "copy" }, { "No audio", "" },
            { NULL, NULL }
        };
        for (int i = 0; cur[i][0]; i++) {
            g_ptr_array_add(g_aenc_displays, g_strdup(cur[i][0]));
            g_ptr_array_add(g_aenc_values, g_strdup(cur[i][1]));
        }
        for (guint i = 0; i < g_audio_encoders->len; i++) {
            const char *v = (const char *)g_ptr_array_index(g_audio_encoders, i);
            gboolean seen = FALSE;
            for (guint k = 0; k < g_aenc_values->len; k++)
                if (strcmp((const char *)g_ptr_array_index(g_aenc_values, k), v) == 0) seen = TRUE;
            if (!seen) {
                g_ptr_array_add(g_aenc_displays, g_strdup(v));
                g_ptr_array_add(g_aenc_values, g_strdup(v));
            }
        }
    }
    /* Raw name lists are no longer needed once display/value pairs exist. */
    g_ptr_array_free(g_video_encoders, TRUE); g_video_encoders = NULL;
    g_ptr_array_free(g_audio_encoders, TRUE); g_audio_encoders = NULL;
    g_ptr_array_free(g_muxers, TRUE); g_muxers = NULL;
    malloc_trim(0);
}

/* ------------------------------------------------------------------ */
/* GUI: link entry handling                                           */
/* ------------------------------------------------------------------ */
static void recount_validation(void)
{
    if (!g_gui) return;
    GtkTextIter start, end;
    gtk_text_buffer_get_bounds(g_buffer, &start, &end);
    gtk_widget_set_visible(g_placeholder, gtk_text_buffer_get_char_count(g_buffer) == 0);
    char *text = gtk_text_buffer_get_text(g_buffer, &start, &end, FALSE);
    char **lines = g_strsplit(text, "\n", -1);
    int valid = 0, invalid = 0;
    for (int i = 0; lines[i]; i++) {
        char *t = trim_dup(lines[i]);
        if (*t) { if (valid_url(t, NULL)) valid++; else invalid++; }
        g_free(t);
    }
    g_strfreev(lines);
    g_free(text);
    char *msg;
    if (valid + invalid == 0) msg = g_strdup("");
    else if (invalid)
        msg = g_strdup_printf("<span foreground=\"#B2AEA9\">%d valid %s</span> <span foreground=\"#77736E\">\u00b7</span> <span foreground=\"#F08080\">%d invalid</span>",
                              valid, valid == 1 ? "link" : "links", invalid);
    else
        msg = g_strdup_printf("<span foreground=\"#B2AEA9\">%d valid %s</span> <span foreground=\"#77736E\">\u00b7</span> <span foreground=\"#93908C\">Ready to add</span>",
                              valid, valid == 1 ? "link" : "links");
    if (g_add_btn) gtk_widget_set_sensitive(g_add_btn, valid > 0);
    gtk_label_set_markup(GTK_LABEL(g_validation_label), msg);
    g_free(msg);
}

static void add_links_from_editor(void)
{
    char *combo_err = validate_settings(&g_cur);
    GtkTextIter start, end;
    gtk_text_buffer_get_bounds(g_buffer, &start, &end);
    char *text = gtk_text_buffer_get_text(g_buffer, &start, &end, FALSE);
    char **lines = g_strsplit(text, "\n", -1);
    GPtrArray *valid_lines = g_ptr_array_new_with_free_func(g_free);
    GPtrArray *invalid_lines = g_ptr_array_new_with_free_func(g_free);
    for (int i = 0; lines[i]; i++) {
        char *t = trim_dup(lines[i]);
        if (!*t) { g_free(t); continue; }
        if (valid_url(t, NULL)) g_ptr_array_add(valid_lines, t);
        else g_ptr_array_add(invalid_lines, t);
    }
    g_strfreev(lines);
    g_free(text);

    if (valid_lines->len == 0) {
        if (invalid_lines->len) {
            char *msg = g_strdup_printf("%d invalid %s: fix or remove them to queue",
                                (int)invalid_lines->len, invalid_lines->len == 1 ? "link" : "links");
            gtk_label_set_text(GTK_LABEL(g_validation_label), msg);
            g_free(msg);
        }
        g_free(combo_err);
        g_ptr_array_free(valid_lines, TRUE);
        g_ptr_array_free(invalid_lines, TRUE);
        return;
    }
    if (combo_err) {
        gtk_label_set_text(GTK_LABEL(g_validation_label), combo_err);
        g_free(combo_err);
        g_ptr_array_free(valid_lines, TRUE);
        g_ptr_array_free(invalid_lines, TRUE);
        return;
    }
    g_free(combo_err);
    /* snapshot settings per job at queue time */
    Settings snap;
    settings_copy(&snap, &g_cur);
    for (guint i = 0; i < valid_lines->len; i++) {
        Job *job = job_new((const char *)g_ptr_array_index(valid_lines, i), &snap);
        build_row(job);
    }
    settings_clear(&snap);
    /* leave invalid lines in the editor for correction */
    GString *remaining = g_string_new("");
    for (guint i = 0; i < invalid_lines->len; i++) {
        if (i) g_string_append_c(remaining, '\n');
        g_string_append(remaining, (const char *)g_ptr_array_index(invalid_lines, i));
    }
    gtk_text_buffer_set_text(g_buffer, remaining->str, -1);
    g_string_free(remaining, TRUE);
    g_ptr_array_free(valid_lines, TRUE);
    g_ptr_array_free(invalid_lines, TRUE);
    recount_validation();
    update_chrome();
    if (g_queue_running) scheduler();
}

static gboolean on_editor_key(GtkEventControllerKey *ctrl, guint keyval,
                              guint keycode, GdkModifierType state, gpointer data)
{
    (void)ctrl; (void)keycode; (void)data;
    if ((keyval == GDK_KEY_Return || keyval == GDK_KEY_KP_Enter) &&
        (state & GDK_CONTROL_MASK)) {
        add_links_from_editor();
        return TRUE;
    }
    return FALSE;
}

static void on_buffer_changed(GtkTextBuffer *buf, gpointer data)
{
    (void)buf; (void)data;
    recount_validation();
}

static void apply_to_waiting(GtkButton *btn, gpointer data)
{
    (void)btn; (void)data;
    char *error = validate_settings(&g_cur);
    if (error) {
        gtk_label_set_text(GTK_LABEL(g_validation_label), error);
        g_free(error);
        return;
    }
    for (GList *l = g_jobs; l; l = l->next) {
        Job *job = l->data;
        if (job->state != JOB_QUEUED) continue;
        settings_clear(&job->snap);
        settings_copy(&job->snap, &g_cur);
        update_job_ui(job);
    }
}

static void on_start_clicked(GtkButton *btn, gpointer data)
{
    (void)btn; (void)data;
    if (g_queue_running) return;
    g_queue_running = TRUE;
    update_chrome();
    scheduler();
}

static void on_folder_dialog_done(GObject *source, GAsyncResult *result, gpointer data)
{
    (void)data;
    GtkFileDialog *dlg = GTK_FILE_DIALOG(source);
    GError *err = NULL;
    GFile *folder = gtk_file_dialog_select_folder_finish(dlg, result, &err);
    if (folder) {
        char *path = g_file_get_path(folder);
        if (path) {
            g_free(g_cur.outdir);
            g_cur.outdir = g_strdup(path);
            gtk_label_set_text(GTK_LABEL(g_path_label), path);
        }
        g_free(path);
        g_object_unref(folder);
    }
    g_clear_error(&err);
}

static void open_folder_picker(void)
{
    GtkFileDialog *dlg = gtk_file_dialog_new();
    gtk_file_dialog_set_title(dlg, "Save to");
    gtk_file_dialog_set_accept_label(dlg, "Use this folder");
    if (g_cur.outdir && *g_cur.outdir) {
        GFile *f = g_file_new_for_path(g_cur.outdir);
        gtk_file_dialog_set_initial_folder(dlg, f);
        g_object_unref(f);
    }
    gtk_file_dialog_select_folder(dlg, GTK_WINDOW(g_window), NULL, on_folder_dialog_done, NULL);
    g_object_unref(dlg);
}

static void on_pick_folder(GtkButton *btn, gpointer data)
{
    (void)btn; (void)data;
    open_folder_picker();
}

static void on_path_label_click(GtkGestureClick *gesture, int n_press, double x, double y, gpointer data)
{
    (void)gesture; (void)n_press; (void)x; (void)y; (void)data;
    open_folder_picker();
}

static void on_toggle_advanced(GtkButton *btn, gpointer data)
{
    (void)btn; (void)data;
    if (!g_adv_box) return;
    gboolean now_visible = !gtk_widget_get_visible(g_adv_box);
    if (now_visible) ensure_advanced_controls();
    gtk_widget_set_visible(g_adv_box, now_visible);
    if (g_adv_chevron)
        gtk_image_set_from_icon_name(GTK_IMAGE(g_adv_chevron),
            now_visible ? "go-down-symbolic" : "go-next-symbolic");
}

/* ------------------------------------------------------------------ */
/* GUI: window construction                                           */
/* ------------------------------------------------------------------ */
static gboolean trim_heap_once(gpointer data)
{
    (void)data;
    malloc_trim(0);
    return G_SOURCE_REMOVE;
}

static gboolean pulse_tick(gpointer data)
{
    (void)data;
    if (!g_gui) return G_SOURCE_CONTINUE;
    for (GList *l = g_jobs; l; l = l->next) {
        Job *job = l->data;
        if (job_is_active(job) && job->percent < 0 && job->progress)
            gtk_progress_bar_pulse(GTK_PROGRESS_BAR(job->progress));
    }
    return G_SOURCE_CONTINUE;
}

static gint64 g_last_apply_us = 0;
static gint64 g_tick_start_us = 0;

static void apply_narrow_layout(gboolean narrow)
{
    static gboolean applied = FALSE;
    static gboolean last_narrow = FALSE;
    if (applied && last_narrow == narrow) return;
    applied = TRUE; last_narrow = narrow;
    g_last_apply_us = g_get_monotonic_time();
    if (g_getenv("FASTDLP_DEBUG_LINES")) {
        printf("[fastdlp-debug] apply_narrow_layout(%d)\n", (int)narrow);
        const char *names[4] = { "window", "page", "adv_grid", "settings_row" };
        GtkWidget *ws[4] = { g_window, g_page_box, g_adv_grid, g_settings_row };
        for (int i = 0; i < 4; i++) {
            if (!ws[i]) continue;
            int mn = 0, nat = 0;
            gtk_widget_measure(ws[i], GTK_ORIENTATION_HORIZONTAL, -1, &mn, &nat, NULL, NULL);
            printf("[fastdlp-debug] min-width %s = %d (nat %d)\n", names[i], mn, nat);
        }
        if (g_format_dropdown) { int mn=0,nat=0; gtk_widget_measure(g_format_dropdown, GTK_ORIENTATION_HORIZONTAL, -1, &mn, &nat, NULL, NULL); printf("[fastdlp-debug] min-width format_drop = %d\n", mn); }
        if (g_muxer_dropdown) { int mn=0,nat=0; gtk_widget_measure(g_muxer_dropdown, GTK_ORIENTATION_HORIZONTAL, -1, &mn, &nat, NULL, NULL); printf("[fastdlp-debug] min-width muxer_drop = %d\n", mn); }
        if (g_venc_dropdown) { int mn=0,nat=0; gtk_widget_measure(g_venc_dropdown, GTK_ORIENTATION_HORIZONTAL, -1, &mn, &nat, NULL, NULL); printf("[fastdlp-debug] min-width venc_drop = %d\n", mn); }
        if (g_aenc_dropdown) { int mn=0,nat=0; gtk_widget_measure(g_aenc_dropdown, GTK_ORIENTATION_HORIZONTAL, -1, &mn, &nat, NULL, NULL); printf("[fastdlp-debug] min-width aenc_drop = %d\n", mn); }
        if (g_accel_dropdown) { int mn=0,nat=0; gtk_widget_measure(g_accel_dropdown, GTK_ORIENTATION_HORIZONTAL, -1, &mn, &nat, NULL, NULL); printf("[fastdlp-debug] min-width accel_drop = %d\n", mn); }
    }
    if (g_page_box) {
        if (narrow) gtk_widget_add_css_class(g_page_box, "narrow");
        else gtk_widget_remove_css_class(g_page_box, "narrow");
    }
    if (g_footer_box) {
        if (narrow) gtk_widget_add_css_class(g_footer_box, "narrow");
        else gtk_widget_remove_css_class(g_footer_box, "narrow");
    }
    if (g_settings_row)
        gtk_orientable_set_orientation(GTK_ORIENTABLE(g_settings_row),
            narrow ? GTK_ORIENTATION_VERTICAL : GTK_ORIENTATION_HORIZONTAL);
    if (g_format_dropdown) gtk_widget_set_hexpand(g_format_dropdown, narrow);
    if (g_quality_grid) {
        for (int i = 0; i < 4; i++) {
            g_object_ref(g_quality_fields[i]);
            gtk_grid_remove(GTK_GRID(g_quality_grid), g_quality_fields[i]);
            gtk_grid_attach(GTK_GRID(g_quality_grid), g_quality_fields[i], narrow ? i % 2 : i, narrow ? i / 2 : 0, 1, 1);
            g_object_unref(g_quality_fields[i]);
        }
    }
    /* Advanced grid: 1x4 row (wide, SVG proportions) -> 2x2 (narrow) */
    if (g_adv_grid && g_f_container && g_f_venc && g_f_aenc && g_f_accel) {
        GtkWidget *fields[4] = { g_f_container, g_f_venc, g_f_aenc, g_f_accel };
        const int wide_req[4] = { -1, -1, -1, -1 };
        for (int i = 0; i < 4; i++) {
            gtk_widget_unparent(fields[i]);
            gtk_widget_set_size_request(fields[i], narrow ? -1 : wide_req[i], -1);
        }
        gtk_grid_set_column_homogeneous(GTK_GRID(g_adv_grid), narrow);
        if (narrow) {
            gtk_grid_attach(GTK_GRID(g_adv_grid), fields[0], 0, 0, 1, 1);
            gtk_grid_attach(GTK_GRID(g_adv_grid), fields[1], 1, 0, 1, 1);
            gtk_grid_attach(GTK_GRID(g_adv_grid), fields[2], 0, 1, 1, 1);
            gtk_grid_attach(GTK_GRID(g_adv_grid), fields[3], 1, 1, 1, 1);
        } else {
            for (int i = 0; i < 4; i++)
                gtk_grid_attach(GTK_GRID(g_adv_grid), fields[i], i, 0, 1, 1);
        }
    }
}

static gboolean on_window_tick(gpointer data)
{
    GtkWidget *widget = data;
    GdkSurface *surface = gtk_native_get_surface(GTK_NATIVE(widget));
    int width = surface ? gdk_surface_get_width(surface) : gtk_widget_get_width(widget);
    gint64 now = g_get_monotonic_time();
    if (!g_tick_start_us) g_tick_start_us = now;
    /* Suppress reactions during initial placement and right after a
       layout switch: the window manager's intermediate sizes would
       otherwise flip-flop the layout. Hysteresis (740/800) adds margin. */
    if (now - g_tick_start_us < 800000 || now - g_last_apply_us < 300000)
        return G_SOURCE_CONTINUE;
    if (width > 0 && width < 740 && !g_narrow) {
        g_narrow = TRUE;
        apply_narrow_layout(TRUE);
    } else if (width > 800 && g_narrow) {
        g_narrow = FALSE;
        apply_narrow_layout(FALSE);
    }
    return G_SOURCE_CONTINUE;
}

static GtkWidget *field_box(const char *label_text, GtkWidget *control)
{
    GtkWidget *v = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    GtkWidget *lab = label_new(label_text, "fastdlp-field-label");
    gtk_box_append(GTK_BOX(v), lab);
    gtk_box_append(GTK_BOX(v), control);
    return v;
}

static int g_demo_width = 1000, g_demo_height = 660;

static void build_window(GtkApplication *app)
{
    GtkIconTheme *icons = gtk_icon_theme_get_for_display(gdk_display_get_default());
    gtk_icon_theme_add_resource_path(icons, "/io/github/fastdlp/icons");
    gtk_window_set_default_icon_name("io.github.fastdlp");
    GtkCssProvider *css = gtk_css_provider_new();
    gtk_css_provider_load_from_string(css, APP_CSS);
    gtk_style_context_add_provider_for_display(gdk_display_get_default(),
        GTK_STYLE_PROVIDER(css), GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    g_object_unref(css);

    g_window = gtk_application_window_new(app);
    gtk_widget_add_css_class(g_window, "fastdlp-window");
    gtk_window_set_title(GTK_WINDOW(g_window), "fastdlp");
    gtk_window_set_icon_name(GTK_WINDOW(g_window), "io.github.fastdlp");
    gtk_window_set_default_size(GTK_WINDOW(g_window), g_demo_width, g_demo_height);
    GListModel *monitors = gdk_display_get_monitors(gtk_widget_get_display(g_window));
    if (g_list_model_get_n_items(monitors) == 1) {
        GdkMonitor *monitor = g_list_model_get_item(monitors, 0);
        GdkRectangle bounds;
        gdk_monitor_get_geometry(monitor, &bounds);
        g_object_unref(monitor);
        if (bounds.height < g_demo_height + 48 || bounds.width < g_demo_width)
            gtk_window_maximize(GTK_WINDOW(g_window));
    }
    if (g_getenv("FASTDLP_DEBUG_LINES")) printf("[fastdlp-debug] default size %dx%d\n", g_demo_width, g_demo_height);
    gtk_widget_set_size_request(g_window, 620, -1);

    GtkSettings *settings = gtk_settings_get_for_display(gdk_display_get_default());
#if GTK_CHECK_VERSION(4, 20, 0)
    g_object_set(settings, "gtk-interface-color-scheme", GTK_INTERFACE_COLOR_SCHEME_DARK, NULL);
#else
    g_object_set(settings, "gtk-application-prefer-dark-theme", TRUE, NULL);
#endif
    /* Avoid setting removed GtkSettings properties on newer GTK releases. */
    if (g_object_class_find_property(G_OBJECT_GET_CLASS(settings), "gtk-media-engine"))
        g_object_set(settings, "gtk-media-engine", "", NULL);

    GtkWidget *root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_window_set_child(GTK_WINDOW(g_window), root);

    /* Let the X11 window manager supply the frame and resize borders. */
    if (!g_str_equal(G_OBJECT_TYPE_NAME(gtk_widget_get_display(g_window)), "GdkX11Display")) {
        GtkWidget *header = gtk_header_bar_new();
        gtk_widget_add_css_class(header, "fastdlp-header");
        gtk_header_bar_set_show_title_buttons(GTK_HEADER_BAR(header), TRUE);
        gtk_header_bar_set_decoration_layout(GTK_HEADER_BAR(header), ":minimize,maximize,close");
        gtk_header_bar_set_title_widget(GTK_HEADER_BAR(header), gtk_label_new(NULL));
        GtkWidget *title_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
        GtkWidget *title_icon = gtk_image_new_from_icon_name("io.github.fastdlp");
        gtk_widget_add_css_class(title_icon, "fastdlp-header-icon");
        gtk_image_set_pixel_size(GTK_IMAGE(title_icon), 20);
        GtkWidget *title = label_new("fastdlp", "fastdlp-title");
        gtk_box_append(GTK_BOX(title_box), title_icon);
        gtk_box_append(GTK_BOX(title_box), title);
        gtk_header_bar_pack_start(GTK_HEADER_BAR(header), title_box);
        /* Keep the draggable header inside the visible surface on Hyprland.
           Its floating frame can clip GTK's invisible resize margins. */
        if (g_getenv("HYPRLAND_INSTANCE_SIGNATURE")) {
            gtk_window_set_decorated(GTK_WINDOW(g_window), FALSE);
            gtk_box_append(GTK_BOX(root), header);
        } else {
            gtk_window_set_titlebar(GTK_WINDOW(g_window), header);
        }
    }

    g_page_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_add_css_class(g_page_box, "fastdlp-page");
    GtkWidget *page_scroll = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(page_scroll),
                                   GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_widget_set_vexpand(page_scroll, TRUE);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(page_scroll), g_page_box);
    gtk_box_append(GTK_BOX(root), page_scroll);
    /* page box expands; queue scrolled inside it takes remaining space */
    gtk_widget_set_vexpand(g_page_box, TRUE);

    GtkWidget *add_head_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    GtkWidget *add_heading = label_new("Add links", "fastdlp-heading");
    gtk_box_append(GTK_BOX(add_head_box), add_heading);
    GtkWidget *spacer1 = label_new("", NULL);
    gtk_widget_set_hexpand(spacer1, TRUE);
    gtk_box_append(GTK_BOX(add_head_box), spacer1);
    GtkWidget *ctrl_hint = label_new("Ctrl+Enter to add", "fastdlp-faint");
    gtk_widget_set_valign(ctrl_hint, GTK_ALIGN_CENTER);
    gtk_widget_set_margin_top(ctrl_hint, 12);
    gtk_box_append(GTK_BOX(add_head_box), ctrl_hint);
    gtk_box_append(GTK_BOX(g_page_box), add_head_box);

    /* multiline editor, ~88px tall, scrolls internally */
    GtkWidget *overlay = gtk_overlay_new();
    GtkWidget *scroll = gtk_scrolled_window_new();
    gtk_widget_add_css_class(scroll, "fastdlp-editor-scroll");
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll),
        GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_propagate_natural_height(GTK_SCROLLED_WINDOW(scroll), FALSE);
    gtk_widget_set_size_request(scroll, -1, 82);
    g_textview = gtk_text_view_new();
    gtk_widget_add_css_class(g_textview, "fastdlp-editor");
    gtk_text_view_set_wrap_mode(GTK_TEXT_VIEW(g_textview), GTK_WRAP_WORD_CHAR);
    gtk_text_view_set_top_margin(GTK_TEXT_VIEW(g_textview), 9);
    gtk_text_view_set_bottom_margin(GTK_TEXT_VIEW(g_textview), 12);
    gtk_text_view_set_left_margin(GTK_TEXT_VIEW(g_textview), 12);
    gtk_text_view_set_right_margin(GTK_TEXT_VIEW(g_textview), 12);
    gtk_text_view_set_accepts_tab(GTK_TEXT_VIEW(g_textview), FALSE);
    g_buffer = gtk_text_view_get_buffer(GTK_TEXT_VIEW(g_textview));
    g_signal_connect(g_buffer, "changed", G_CALLBACK(on_buffer_changed), NULL);
    GtkEventController *keyctrl = gtk_event_controller_key_new();
    g_signal_connect(keyctrl, "key-pressed", G_CALLBACK(on_editor_key), NULL);
    gtk_widget_add_controller(g_textview, GTK_EVENT_CONTROLLER(keyctrl));
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), g_textview);
    g_placeholder = label_new("Paste one URL per line", "fastdlp-placeholder");
    gtk_widget_set_halign(g_placeholder, GTK_ALIGN_START);
    gtk_widget_set_valign(g_placeholder, GTK_ALIGN_START);
    gtk_widget_set_margin_start(g_placeholder, 13);
    gtk_widget_set_margin_top(g_placeholder, 9);
    gtk_overlay_set_child(GTK_OVERLAY(overlay), scroll);
    gtk_widget_set_can_target(g_placeholder, FALSE);
    gtk_overlay_add_overlay(GTK_OVERLAY(overlay), g_placeholder);
    gtk_box_append(GTK_BOX(g_page_box), overlay);

    GtkWidget *row2 = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    gtk_widget_set_margin_top(row2, 8);
    g_validation_label = label_new("", "fastdlp-validation");
    gtk_widget_set_hexpand(g_validation_label, TRUE);
    gtk_box_append(GTK_BOX(row2), g_validation_label);
    GtkWidget *add_btn = gtk_button_new();
    g_add_btn = add_btn;
    gtk_widget_set_tooltip_text(add_btn, "Queue valid links (Ctrl+Enter)");
    gtk_widget_add_css_class(add_btn, "fastdlp-btn");
    {
        GtkWidget *ab = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 7);
        GtkWidget *plus = gtk_image_new_from_icon_name("list-add-symbolic");
        gtk_image_set_pixel_size(GTK_IMAGE(plus), 14);
        gtk_box_append(GTK_BOX(ab), plus);
        gtk_box_append(GTK_BOX(ab), gtk_label_new("Add to queue"));
        gtk_button_set_child(GTK_BUTTON(add_btn), ab);
    }
    g_signal_connect(add_btn, "clicked", G_CALLBACK(add_links_from_editor), NULL);
    gtk_box_append(GTK_BOX(row2), add_btn);
    gtk_box_append(GTK_BOX(g_page_box), row2);
    GtkWidget *sep1 = gtk_separator_new(GTK_ORIENTATION_HORIZONTAL);
    gtk_widget_add_css_class(sep1, "fastdlp-sep");
    gtk_widget_set_margin_top(sep1, 12);
    gtk_box_append(GTK_BOX(g_page_box), sep1);

    /* output settings row */
    const char *preset_labels[N_PRESETS + 1];
    for (int i = 0; i < N_PRESETS; i++) preset_labels[i] = PRESETS[i].label;
    preset_labels[N_PRESETS] = NULL;
    g_format_dropdown = gtk_drop_down_new_from_strings((const char *const *)preset_labels);
    compact_dropdown(g_format_dropdown);
    gtk_widget_add_css_class(g_format_dropdown, "fastdlp-drop");
    gtk_widget_add_css_class(g_format_dropdown, "fastdlp-drop-lg");
    gtk_widget_set_size_request(g_format_dropdown, 258, -1);
    g_signal_connect(g_format_dropdown, "notify::selected", G_CALLBACK(on_format_changed), NULL);

    GtkWidget *path_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_add_css_class(path_box, "fastdlp-path-box");
    gtk_widget_set_hexpand(path_box, TRUE);
    GtkWidget *folder_btn_l = gtk_button_new_from_icon_name("folder-symbolic");
    gtk_widget_add_css_class(folder_btn_l, "fastdlp-flat-icon");
    gtk_widget_set_tooltip_text(folder_btn_l, "Choose folder");
    g_signal_connect(folder_btn_l, "clicked", G_CALLBACK(on_pick_folder), NULL);
    g_path_label = label_new(g_cur.outdir ? g_cur.outdir : "", NULL);
    gtk_label_set_ellipsize(GTK_LABEL(g_path_label), PANGO_ELLIPSIZE_MIDDLE);
    gtk_widget_set_hexpand(g_path_label, TRUE);
    gtk_widget_set_margin_start(g_path_label, 2);
    gtk_widget_set_margin_end(g_path_label, 4);
    GtkGesture *path_click = gtk_gesture_click_new();
    g_signal_connect(path_click, "pressed", G_CALLBACK(on_path_label_click), NULL);
    gtk_widget_add_controller(g_path_label, GTK_EVENT_CONTROLLER(path_click));
    GtkWidget *vsep = gtk_separator_new(GTK_ORIENTATION_VERTICAL);
    gtk_widget_add_css_class(vsep, "fastdlp-vsep");
    GtkWidget *folder_btn = gtk_button_new_from_icon_name("folder-symbolic");
    gtk_widget_add_css_class(folder_btn, "fastdlp-flat-icon");
    gtk_widget_set_tooltip_text(folder_btn, "Choose folder");
    g_signal_connect(folder_btn, "clicked", G_CALLBACK(on_pick_folder), NULL);
    gtk_box_append(GTK_BOX(path_box), folder_btn_l);
    gtk_box_append(GTK_BOX(path_box), g_path_label);
    gtk_box_append(GTK_BOX(path_box), vsep);
    gtk_box_append(GTK_BOX(path_box), folder_btn);

    g_settings_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 16);
    gtk_widget_set_margin_top(g_settings_row, 14);
    GtkWidget *format_field = field_box("Format", g_format_dropdown);
    gtk_widget_set_size_request(format_field, 258, -1);
    GtkWidget *save_field = field_box("Save to", path_box);
    gtk_widget_set_hexpand(save_field, TRUE);
    /* Advanced toggle button, inline at row right (per reference) */
    GtkWidget *adv_btn = gtk_button_new();
    gtk_widget_add_css_class(adv_btn, "fastdlp-adv-btn");
    gtk_widget_set_size_request(adv_btn, 128, -1);
    gtk_widget_set_valign(adv_btn, GTK_ALIGN_END);
    GtkWidget *adv_btn_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 7);
    GtkWidget *adv_icon = gtk_image_new_from_icon_name("document-properties-symbolic");
    gtk_image_set_pixel_size(GTK_IMAGE(adv_icon), 15);
    gtk_box_append(GTK_BOX(adv_btn_box), adv_icon);
    gtk_box_append(GTK_BOX(adv_btn_box), gtk_label_new("Advanced"));
    GtkWidget *adv_sp = label_new("", NULL);
    gtk_widget_set_hexpand(adv_sp, TRUE);
    gtk_box_append(GTK_BOX(adv_btn_box), adv_sp);
    g_adv_chevron = gtk_image_new_from_icon_name("go-down-symbolic");
    gtk_image_set_pixel_size(GTK_IMAGE(g_adv_chevron), 14);
    gtk_box_append(GTK_BOX(adv_btn_box), g_adv_chevron);
    gtk_button_set_child(GTK_BUTTON(adv_btn), adv_btn_box);
    g_signal_connect(adv_btn, "clicked", G_CALLBACK(on_toggle_advanced), NULL);
    GtkWidget *adv_field = field_box("", adv_btn);
    /* no visible label for the button column: empty label keeps alignment */
    gtk_box_append(GTK_BOX(g_settings_row), format_field);
    gtk_box_append(GTK_BOX(g_settings_row), save_field);
    gtk_box_append(GTK_BOX(g_settings_row), adv_field);
    gtk_box_append(GTK_BOX(g_page_box), g_settings_row);

    g_quality_grid = gtk_grid_new();
    gtk_grid_set_column_homogeneous(GTK_GRID(g_quality_grid), TRUE);
    gtk_grid_set_column_spacing(GTK_GRID(g_quality_grid), 12);
    gtk_grid_set_row_spacing(GTK_GRID(g_quality_grid), 10);
    gtk_widget_set_margin_top(g_quality_grid, 14);
    const char *res_labels[] = { "Maximum available", "Up to 8K · 4320p", "Up to 4K · 2160p", "Up to 1440p", "Up to 1080p", "Up to 720p", "Up to 480p", NULL };
    const char *quality_labels[] = { "Very high", "High", "Balanced", NULL };
    const char *video_labels[] = { "Auto · quality based", "2 Mb/s", "5 Mb/s", "10 Mb/s", "20 Mb/s", "40 Mb/s", "80 Mb/s", NULL };
    const char *audio_labels[] = { "Auto · best for quality", "128 kb/s", "192 kb/s", "256 kb/s", "320 kb/s", NULL };
    const char **choices[] = { res_labels, quality_labels, video_labels, audio_labels };
    const char *field_names[] = { "Download resolution", "Conversion quality", "Video bitrate", "Audio bitrate" };
    const char *tips[] = {
        "Maximum fetches the highest resolution offered by the source. Conversion preserves those dimensions without upscaling.",
        "Very high favors quality and larger files. Applies when bitrate is Auto; original and copied streams are unchanged.",
        "Target video bitrate for conversion. Auto uses encoder quality control; an explicit bitrate overrides video quality.",
        "Target audio bitrate for lossy conversion. Original, copied, and lossless audio keep their original quality."
    };
    for (int i = 0; i < 4; i++) {
        g_quality_drops[i] = gtk_drop_down_new_from_strings((const char *const *)choices[i]);
        compact_dropdown(g_quality_drops[i]);
        gtk_widget_add_css_class(g_quality_drops[i], "fastdlp-drop");
        gtk_widget_set_hexpand(g_quality_drops[i], TRUE);
        gtk_widget_set_tooltip_text(g_quality_drops[i], tips[i]);
        g_quality_fields[i] = field_box(field_names[i], g_quality_drops[i]);
        gtk_grid_attach(GTK_GRID(g_quality_grid), g_quality_fields[i], i, 0, 1, 1);
    }
    int selected[4] = { 0, g_cur.quality, 0, 0 };
    for (guint i = 0; i < G_N_ELEMENTS(RES_VALUES); i++) if (RES_VALUES[i] == g_cur.max_height) selected[0] = i;
    for (guint i = 0; i < G_N_ELEMENTS(VIDEO_KBPS); i++) if (VIDEO_KBPS[i] == g_cur.video_kbps) selected[2] = i;
    for (guint i = 0; i < G_N_ELEMENTS(AUDIO_KBPS); i++) if (AUDIO_KBPS[i] == g_cur.audio_kbps) selected[3] = i;
    for (int i = 0; i < 4; i++) {
        gtk_drop_down_set_selected(GTK_DROP_DOWN(g_quality_drops[i]), selected[i]);
        g_signal_connect(g_quality_drops[i], "notify::selected", G_CALLBACK(on_quality_changed), NULL);
    }
    gtk_box_append(GTK_BOX(g_page_box), g_quality_grid);
    refresh_quality_controls();

    /* Advanced region (toggled by the in-row Advanced button; visible by default) */
    g_adv_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_set_margin_top(g_adv_box, 12);
    g_compat_label = label_new("", "fastdlp-compat");
    gtk_label_set_wrap(GTK_LABEL(g_compat_label), TRUE);
    gtk_widget_set_visible(g_compat_label, FALSE);
    gtk_box_append(GTK_BOX(g_adv_box), g_compat_label);
    gtk_box_append(GTK_BOX(g_page_box), g_adv_box);
    gtk_widget_set_visible(g_adv_box, FALSE);
    gtk_image_set_from_icon_name(GTK_IMAGE(g_adv_chevron), "go-next-symbolic");

    /* Queue */
    GtkWidget *qhead = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_set_margin_top(qhead, 16);
    gtk_widget_set_margin_bottom(qhead, 8);
    GtkWidget *qheading = label_new("Queue", "fastdlp-heading inline");
    gtk_box_append(GTK_BOX(qhead), qheading);
    g_queue_count_label = label_new("", "fastdlp-faint");
    gtk_box_append(GTK_BOX(qhead), g_queue_count_label);
    GtkWidget *qspacer = label_new("", NULL);
    gtk_widget_set_hexpand(qspacer, TRUE);
    gtk_box_append(GTK_BOX(qhead), qspacer);
    g_queue_active_label = label_new("", "fastdlp-faint");
    gtk_box_append(GTK_BOX(qhead), g_queue_active_label);
    g_apply_btn = gtk_button_new_with_label("Apply to waiting");
    gtk_widget_add_css_class(g_apply_btn, "fastdlp-btn");
    gtk_widget_set_tooltip_text(g_apply_btn, "Use the current format, quality and save folder for all waiting items");
    g_signal_connect(g_apply_btn, "clicked", G_CALLBACK(apply_to_waiting), NULL);
    gtk_box_append(GTK_BOX(qhead), g_apply_btn);
    g_clear_btn = gtk_button_new_with_label("Clear finished");
    gtk_widget_add_css_class(g_clear_btn, "fastdlp-btn");
    gtk_widget_set_tooltip_text(g_clear_btn, "Remove completed, failed, and cancelled jobs; keep saved files");
    g_signal_connect(g_clear_btn, "clicked", G_CALLBACK(clear_finished), NULL);
    gtk_box_append(GTK_BOX(qhead), g_clear_btn);
    gtk_box_append(GTK_BOX(g_page_box), qhead);
    GtkWidget *sep2 = gtk_separator_new(GTK_ORIENTATION_HORIZONTAL);
    gtk_widget_add_css_class(sep2, "fastdlp-sep");
    gtk_widget_set_margin_bottom(sep2, 2);
    gtk_box_append(GTK_BOX(g_page_box), sep2);

    GtkWidget *qscroll = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(qscroll),
        GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_min_content_height(GTK_SCROLLED_WINDOW(qscroll), 88);
    gtk_widget_set_vexpand(qscroll, TRUE);
    gtk_widget_set_hexpand(qscroll, TRUE);
    g_queue_listbox = gtk_list_box_new();
    gtk_widget_add_css_class(g_queue_listbox, "fastdlp-queue");
    gtk_list_box_set_selection_mode(GTK_LIST_BOX(g_queue_listbox), GTK_SELECTION_NONE);
    GtkWidget *empty = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
    GtkWidget *empty_icon = gtk_image_new_from_icon_name("folder-download-symbolic");
    gtk_image_set_pixel_size(GTK_IMAGE(empty_icon), 36);
    gtk_widget_add_css_class(empty_icon, "fastdlp-icon-queued");
    gtk_box_append(GTK_BOX(empty), empty_icon);
    gtk_box_append(GTK_BOX(empty), gtk_label_new("Your queue is ready"));
    GtkWidget *hint = gtk_label_new("Paste links above, choose a format, and start downloading.");
    gtk_widget_add_css_class(hint, "fastdlp-muted");
    gtk_label_set_wrap(GTK_LABEL(hint), TRUE);
    gtk_box_append(GTK_BOX(empty), hint);
    gtk_widget_set_margin_top(empty, 40);
    gtk_widget_set_valign(empty, GTK_ALIGN_START);
    gtk_widget_set_halign(empty, GTK_ALIGN_CENTER);
    gtk_list_box_set_placeholder(GTK_LIST_BOX(g_queue_listbox), empty);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(qscroll), g_queue_listbox);
    gtk_box_append(GTK_BOX(g_page_box), qscroll);

    /* footer */
    g_footer_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    gtk_widget_add_css_class(g_footer_box, "fastdlp-footer");
    g_footer_summary = label_new("No downloads yet", "fastdlp-muted");
    gtk_widget_set_hexpand(g_footer_summary, TRUE);
    gtk_box_append(GTK_BOX(g_footer_box), g_footer_summary);
    g_start_btn = gtk_button_new_with_label("Start queue");
    gtk_widget_add_css_class(g_start_btn, "fastdlp-primary");
    gtk_widget_set_sensitive(g_start_btn, FALSE);
    g_signal_connect(g_start_btn, "clicked", G_CALLBACK(on_start_clicked), NULL);
    gtk_box_append(GTK_BOX(g_footer_box), g_start_btn);
    gtk_box_append(GTK_BOX(root), g_footer_box);

    g_timeout_add(200, on_window_tick, g_window);
    g_signal_connect(g_window, "close-request", G_CALLBACK(on_window_close), NULL);

    if (g_demo_width > 0 && g_demo_width < 760) { g_narrow = TRUE; apply_narrow_layout(TRUE); }
    g_syncing_ui = TRUE;
    if (g_format_dropdown)
        gtk_drop_down_set_selected(GTK_DROP_DOWN(g_format_dropdown), g_cur.preset);
    g_syncing_ui = FALSE;
    refresh_compat_label();
    recount_validation();
    update_chrome();
    g_timeout_add(150, pulse_tick, NULL);
    /* One-shot heap trim after first-frame transients (icon/font/style
       caches) have settled; returns free top-of-heap pages to the OS. */
    g_timeout_add(700, trim_heap_once, NULL);
}

/* Encoder inventories and hundreds of model strings are only needed by Advanced. */
static void ensure_advanced_controls(void)
{
    if (g_adv_grid) return;
    load_ffmpeg_lists();
    GtkWidget *adv_grid = gtk_grid_new();
    g_adv_grid = adv_grid;
    gtk_grid_set_row_spacing(GTK_GRID(adv_grid), 8);
    gtk_grid_set_column_spacing(GTK_GRID(adv_grid), 16);
    gtk_grid_set_column_homogeneous(GTK_GRID(adv_grid), g_narrow);
    g_muxer_dropdown = make_dropdown_from_array(g_muxer_displays);
    g_venc_dropdown = make_dropdown_from_array(g_venc_displays);
    g_aenc_dropdown = make_dropdown_from_array(g_aenc_displays);
    {
        const char *accels[] = { "Auto · GPU preferred", "VA-API (GPU)", "NVIDIA NVENC (GPU)", "CPU only (software)", NULL };
        g_accel_dropdown = gtk_drop_down_new_from_strings(accels);
        compact_dropdown(g_accel_dropdown);
        gtk_widget_add_css_class(g_accel_dropdown, "fastdlp-drop");
        gtk_widget_set_hexpand(g_accel_dropdown, TRUE);
    }
    g_signal_connect(g_muxer_dropdown, "notify::selected", G_CALLBACK(on_advanced_changed), NULL);
    g_signal_connect(g_venc_dropdown, "notify::selected", G_CALLBACK(on_advanced_changed), NULL);
    g_signal_connect(g_aenc_dropdown, "notify::selected", G_CALLBACK(on_advanced_changed), NULL);
    g_signal_connect(g_accel_dropdown, "notify::selected", G_CALLBACK(on_advanced_changed), NULL);
    GtkWidget *f_container = field_box("Container", g_muxer_dropdown);
    gtk_widget_set_size_request(f_container, -1, -1);
    GtkWidget *f_venc = field_box("Video encoder", g_venc_dropdown);
    gtk_widget_set_size_request(f_venc, -1, -1);
    GtkWidget *f_aenc = field_box("Audio encoder", g_aenc_dropdown);
    gtk_widget_set_size_request(f_aenc, -1, -1);
    GtkWidget *f_accel = field_box("Acceleration", g_accel_dropdown);
    gtk_widget_set_hexpand(f_accel, TRUE);
    g_f_container = f_container; g_f_venc = f_venc; g_f_aenc = f_aenc; g_f_accel = f_accel;
    g_object_ref(f_container); g_object_ref(f_venc); g_object_ref(f_aenc); g_object_ref(f_accel);
    gtk_grid_attach(GTK_GRID(adv_grid), f_container, 0, 0, 1, 1);
    gtk_grid_attach(GTK_GRID(adv_grid), f_venc, 1, 0, 1, 1);
    gtk_grid_attach(GTK_GRID(adv_grid), f_aenc, g_narrow ? 0 : 2, g_narrow ? 1 : 0, 1, 1);
    gtk_grid_attach(GTK_GRID(adv_grid), f_accel, g_narrow ? 1 : 3, g_narrow ? 1 : 0, 1, 1);
    gtk_box_prepend(GTK_BOX(g_adv_box), adv_grid);
    sync_advanced_dropdowns_from_settings();
}

/* ------------------------------------------------------------------ */
/* Window close: cancel everything, kill children, clean tmpdirs      */
/* ------------------------------------------------------------------ */
static gboolean on_window_close(GtkWidget *window, gpointer data)
{
    (void)window; (void)data;
    for (GList *l = g_jobs; l; l = l->next) {
        Job *job = l->data;
        if (job_is_active(job)) {
            job->cancelled = TRUE;
            if (job->proc) {
                g_subprocess_send_signal(job->proc, SIGTERM);
                g_subprocess_send_signal(job->proc, SIGKILL);
            }
        }
    }
    for (GList *l = g_jobs; l; l = l->next) {
        Job *job = l->data;
        if (!job_is_active(job)) cleanup_tmpdir(job);
        else cleanup_tmpdir(job);
    }
    return FALSE; /* allow destruction */
}

/* ------------------------------------------------------------------ */
/* CLI parsing                                                        */
/* ------------------------------------------------------------------ */
static const char *opt_value(int argc, char **argv, const char *name)
{
    for (int i = 1; i + 1 < argc; i++)
        if (strcmp(argv[i], name) == 0) return argv[i + 1];
    return NULL;
}
static gboolean opt_flag(int argc, char **argv, const char *name)
{
    for (int i = 1; i < argc; i++) if (strcmp(argv[i], name) == 0) return TRUE;
    return FALSE;
}

static char *default_outdir(void)
{
    const char *dl = g_get_user_special_dir(G_USER_DIRECTORY_DOWNLOAD);
    if (dl && g_file_test(dl, G_FILE_TEST_IS_DIR)) return g_strdup(dl);
    return g_build_path("/", g_get_home_dir(), "Downloads", NULL);
}

static void init_default_settings(void)
{
    memset(&g_cur, 0, sizeof(g_cur));
    settings_apply_preset(&g_cur, PRESET_ORIGINAL);
    g_cur.accel = ACCEL_AUTO;
    g_cur.outdir = default_outdir();
}

static gboolean apply_cli_settings(int argc, char **argv)
{
    const char *out = opt_value(argc, argv, "--out");
    if (!out) out = opt_value(argc, argv, "--demo-out");
    if (out) { g_free(g_cur.outdir); g_cur.outdir = g_strdup(out); }
    const char *preset = opt_value(argc, argv, "--preset");
    if (!preset) preset = opt_value(argc, argv, "--demo-preset");
    if (preset) {
        Preset p = preset_from_id(preset);
        settings_apply_preset(&g_cur, p);
    }
    const char *muxer = opt_value(argc, argv, "--muxer");
    const char *venc = opt_value(argc, argv, "--venc");
    const char *aenc = opt_value(argc, argv, "--aenc");
    if (muxer || venc || aenc) {
        g_cur.preset = PRESET_CUSTOM;
        if (muxer) { g_free(g_cur.muxer); g_cur.muxer = g_strdup(muxer); }
        if (venc) { g_free(g_cur.venc); g_cur.venc = g_strdup(venc); }
        if (aenc) { g_free(g_cur.aenc); g_cur.aenc = g_strdup(aenc); }
        g_free(g_cur.ext); g_cur.ext = g_strdup("");
        g_cur.audio_only = is_audio_muxer(g_cur.muxer) || enc_is_none(g_cur.venc);
    }
    const char *accel = opt_value(argc, argv, "--accel");
    if (accel) accel_from_string(accel, &g_cur.accel);
    const char *quality = opt_value(argc, argv, "--quality");
    if (quality) {
        if (streq0(quality, "maximum") || streq0(quality, "very-high")) g_cur.quality = 0;
        else if (streq0(quality, "high")) g_cur.quality = 1;
        else if (streq0(quality, "balanced")) g_cur.quality = 2;
        else { fprintf(stderr, "Quality must be maximum, high, or balanced.\n"); return FALSE; }
    }
    const char *flags[] = { "--max-height", "--video-bitrate", "--audio-bitrate" };
    int *targets[] = { &g_cur.max_height, &g_cur.video_kbps, &g_cur.audio_kbps };
    const int *values[] = { RES_VALUES, VIDEO_KBPS, AUDIO_KBPS };
    const guint counts[] = { G_N_ELEMENTS(RES_VALUES), G_N_ELEMENTS(VIDEO_KBPS), G_N_ELEMENTS(AUDIO_KBPS) };
    for (int i = 0; i < 3; i++) {
        const char *value = opt_value(argc, argv, flags[i]);
        if (!value) continue;
        char *end = NULL;
        gint64 parsed = streq0(value, "auto") || streq0(value, "max") ? 0 : g_ascii_strtoll(value, &end, 10);
        gboolean found = FALSE;
        if (!end || (end != value && !*end))
            for (guint j = 0; j < counts[i]; j++) if (parsed == values[i][j]) { found = TRUE; *targets[i] = parsed; break; }
        if (!found) { fprintf(stderr, "Unsupported value for %s; use an offered resolution or bitrate (kb/s), or auto.\n", flags[i]); return FALSE; }
    }
    return TRUE;
}

static gboolean cancel_after_cb(gpointer data)
{
    Job *job = (Job *)data;
    if (!job_is_terminal(job)) {
        printf("[fastdlp] cancel-after timer: cancelling job %d\n", job->id);
        cancel_job(job);
    }
    return G_SOURCE_REMOVE;
}

static int run_headless_jobs(GList *urls)
{
    g_headless = TRUE;
    g_headless_loop = g_main_loop_new(NULL, FALSE);
    Settings snap;
    settings_copy(&snap, &g_cur);
    Job *first = NULL;
    for (GList *l = urls; l; l = l->next) {
        char *u = trim_dup((const char *)l->data);
        if (!*u) { g_free(u); continue; }
        Job *job = job_new(u, &snap);
        if (!first) first = job;
        printf("[fastdlp] queued job %d: %s (preset %s, muxer=%s venc=%s aenc=%s accel=%d out=%s)\n",
               job->id, u, snap.preset < N_PRESETS ? PRESETS[snap.preset].id : "custom",
               snap.muxer, snap.venc, snap.aenc, (int)snap.accel, snap.outdir);
        g_free(u);
    }
    settings_clear(&snap);
    if (!first) { fprintf(stderr, "[fastdlp] no URLs to run\n"); return 2; }
    if (g_cancel_after_sec > 0)
        g_timeout_add((guint)(g_cancel_after_sec * 1000.0), cancel_after_cb, first);
    g_queue_running = TRUE;
    scheduler();
    /* Immediate launch failures can finish the queue before the loop starts. */
    gboolean pending = FALSE;
    for (GList *l = g_jobs; l; l = l->next)
        if (!job_is_terminal(l->data)) { pending = TRUE; break; }
    if (pending) g_main_loop_run(g_headless_loop);
    int rc = 0;
    for (GList *l = g_jobs; l; l = l->next) {
        Job *job = l->data;
        printf("[fastdlp] RESULT job %d state=%d output=%s error=%s\n", job->id,
               (int)job->state, job->output_path ? job->output_path : "",
               job->error ? job->error : "");
        if (job->state == JOB_FAILED) rc = 1;
        else if (job->state == JOB_CANCELLED && rc == 0) rc = 3;
        else if (job->state != JOB_COMPLETED && rc == 0) rc = 1;
    }
    g_main_loop_unref(g_headless_loop);
    g_headless_loop = NULL;
    return rc;
}

/* self-test: fail once, then retry the same job through retry_job() */
static Job *g_retry_test_job = NULL;
static int g_retry_phase = 0;
static gboolean retry_poll_cb(gpointer data)
{
    (void)data;
    if (!g_retry_test_job) return G_SOURCE_CONTINUE;
    if (g_retry_phase == 0 && g_retry_test_job->state == JOB_FAILED) {
        printf("[fastdlp] RETRY_TEST first attempt failed as expected, retrying\n");
        g_retry_phase = 1;
        g_retry_pending = FALSE;
        retry_job(g_retry_test_job);
        return G_SOURCE_CONTINUE;
    }
    if (g_retry_phase == 1 && job_is_terminal(g_retry_test_job)) {
        printf("[fastdlp] RETRY_TEST second attempt terminal state=%d\n", (int)g_retry_test_job->state);
        g_main_loop_quit(g_headless_loop);
        return G_SOURCE_REMOVE;
    }
    return G_SOURCE_CONTINUE;
}

static int run_retry_self_test(const char *bad_url)
{
    g_headless = TRUE;
    g_headless_loop = g_main_loop_new(NULL, FALSE);
    Settings snap;
    settings_copy(&snap, &g_cur);
    g_retry_pending = TRUE;
    g_retry_test_job = job_new(bad_url, &snap);
    settings_clear(&snap);
    g_timeout_add(150, retry_poll_cb, NULL);
    g_queue_running = TRUE;
    scheduler();
    g_main_loop_run(g_headless_loop);
    int rc = (g_retry_phase == 1) ? 0 : 1;
    printf("[fastdlp] RETRY_TEST %s\n", rc == 0 ? "PASS" : "FAIL");
    return rc;
}

static int run_probe_only(void)
{
    g_headless = TRUE;
    g_headless_loop = g_main_loop_new(NULL, FALSE);
    launch_hardware_probes();
    guint start = g_get_monotonic_time() / 1000;
    while ((g_hw_vaapi < 0 || g_hw_nvenc < 0) &&
           (g_get_monotonic_time() / 1000 - start) < 20000) {
        g_main_context_iteration(NULL, TRUE);
    }
    printf("VAAPI=%s\nNVENC=%s\n",
           g_hw_vaapi > 0 ? "available" : "unavailable",
           g_hw_nvenc > 0 ? "available" : "unavailable");
    return g_hw_vaapi > 0 ? 0 : 1;
}

static int run_check_urls(const char *path)
{
    char *contents = NULL;
    if (!g_file_get_contents(path, &contents, NULL, NULL)) {
        fprintf(stderr, "cannot read %s\n", path);
        return 2;
    }
    char **lines = g_strsplit(contents, "\n", -1);
    int valid = 0, invalid = 0;
    for (int i = 0; lines[i]; i++) {
        char *t = trim_dup(lines[i]);
        if (!*t) { g_free(t); continue; }
        gboolean ok = valid_url(t, NULL);
        printf("%s %s\n", ok ? "VALID" : "INVALID", t);
        if (ok) valid++; else invalid++;
        g_free(t);
    }
    printf("SUMMARY valid=%d invalid=%d\n", valid, invalid);
    g_strfreev(lines);
    g_free(contents);
    return 0;
}

/* GUI demo seeding (screenshot / manual verification) */
static char *g_demo_good = NULL, *g_demo_slow = NULL, *g_demo_bad = NULL;
static char *g_demo_extra = NULL, *g_demo_extra2 = NULL;
static gboolean demo_seed_idle(gpointer data)
{
    (void)data;
    Settings snap;
    settings_copy(&snap, &g_cur);
    if (g_demo_good) build_row(job_new(g_demo_good, &snap));
    if (g_demo_bad) build_row(job_new(g_demo_bad, &snap));
    if (g_demo_slow) build_row(job_new(g_demo_slow, &snap));
    if (g_demo_extra) build_row(job_new(g_demo_extra, &snap));
    if (g_demo_extra2) build_row(job_new(g_demo_extra2, &snap));
    settings_clear(&snap);
    update_chrome();
    g_queue_running = TRUE;
    update_chrome();
    scheduler();
    return G_SOURCE_REMOVE;
}

static GtkApplication *g_app = NULL;
static void on_activate(GtkApplication *app, gpointer data)
{
    (void)data;
    if (g_window) { gtk_window_present(GTK_WINDOW(g_window)); return; }
    build_window(app);
    gtk_window_present(GTK_WINDOW(g_window));
    if (g_demo_good || g_demo_slow || g_demo_bad || g_demo_extra || g_demo_extra2)
        g_idle_add(demo_seed_idle, NULL);
}

static gboolean quit_after_cb(gpointer data)
{
    (void)data;
    if (g_app) g_application_quit(G_APPLICATION(g_app));
    if (g_headless_loop) g_main_loop_quit(g_headless_loop);
    return G_SOURCE_REMOVE;
}

int main(int argc, char **argv)
{
    /* Memory diet, applied before any heavy allocation. All env defaults
       respect values the user already set. */
    if (!g_getenv("GSK_RENDERER")) setenv("GSK_RENDERER", "cairo", 0);
    if (!g_getenv("GSETTINGS_BACKEND")) setenv("GSETTINGS_BACKEND", "memory", 0);
    mallopt(M_ARENA_MAX, 1);
    mallopt(M_TRIM_THRESHOLD, 64 * 1024);
    mallopt(M_MMAP_THRESHOLD, 64 * 1024);
    /* version first (works with no display) */
    if (opt_flag(argc, argv, "--version") || opt_flag(argc, argv, "-V")) {
        printf("fastdlp 0.1.0 (yt-dlp engine: %s)\n",
               "bundled checkout");
        return 0;
    }
    discover_tools();
    init_default_settings();

    /* --- headless / test modes (no GTK init, no display needed) --- */
    if (opt_flag(argc, argv, "--check-urls")) {
        const char *f = opt_value(argc, argv, "--check-urls");
        return run_check_urls(f ? f : "");
    }
    if (opt_flag(argc, argv, "--check-combo")) {
        if (!apply_cli_settings(argc, argv)) return 2;
        char *err = validate_settings(&g_cur);
        if (err) { printf("INCOMPATIBLE: %s\n", err); g_free(err); return 2; }
        printf("COMPATIBLE\n");
        return 0;
    }
    if (opt_flag(argc, argv, "--probe-hw")) {
        return run_probe_only();
    }
    if (opt_flag(argc, argv, "--self-test-retry")) {
        if (!apply_cli_settings(argc, argv)) return 2;
        const char *u = opt_value(argc, argv, "--self-test-retry");
        return run_retry_self_test(u ? u : "http://127.0.0.1:9/nope.mp4");
    }
    if (opt_flag(argc, argv, "--run-url") || opt_flag(argc, argv, "--run-queue")) {
        if (!apply_cli_settings(argc, argv)) return 2;
        const char *ca = opt_value(argc, argv, "--cancel-after");
        if (ca) g_cancel_after_sec = g_ascii_strtod(ca, NULL);
        char *err = validate_settings(&g_cur);
        if (err && g_cur.preset != PRESET_ORIGINAL) {
            printf("[fastdlp] INCOMPATIBLE: %s\n", err);
            g_free(err);
            return 2;
        }
        g_free(err);
        GList *urls = NULL;
        const char *one = opt_value(argc, argv, "--run-url");
        if (one) urls = g_list_append(urls, g_strdup(one));
        const char *qf = opt_value(argc, argv, "--run-queue");
        if (qf) {
            char *contents = NULL;
            if (g_file_get_contents(qf, &contents, NULL, NULL)) {
                char **lines = g_strsplit(contents, "\n", -1);
                for (int i = 0; lines[i]; i++) {
                    char *t = trim_dup(lines[i]);
                    if (*t) urls = g_list_append(urls, t); else g_free(t);
                }
                g_strfreev(lines);
                g_free(contents);
            }
        }
        return run_headless_jobs(urls);
    }

    /* --- GUI mode --- */
    if (!apply_cli_settings(argc, argv)) return 2;
    const char *dw = opt_value(argc, argv, "--demo-width");
    const char *dh = opt_value(argc, argv, "--demo-height");
    if (dw) g_demo_width = (int)g_ascii_strtod(dw, NULL);
    if (dh) g_demo_height = (int)g_ascii_strtod(dh, NULL);
    const char *dg = opt_value(argc, argv, "--demo-good");
    const char *ds = opt_value(argc, argv, "--demo-slow");
    const char *db = opt_value(argc, argv, "--demo-bad");
    if (dg) g_demo_good = g_strdup(dg);
    if (ds) g_demo_slow = g_strdup(ds);
    if (db) g_demo_bad = g_strdup(db);
    const char *e1 = opt_value(argc, argv, "--demo-extra");
    const char *e2 = opt_value(argc, argv, "--demo-extra2");
    if (e1) g_demo_extra = g_strdup(e1);
    if (e2) g_demo_extra2 = g_strdup(e2);

    g_gui = TRUE;
    g_app = gtk_application_new("io.github.fastdlp", G_APPLICATION_DEFAULT_FLAGS);
    g_signal_connect(g_app, "activate", G_CALLBACK(on_activate), NULL);
    const char *qa = opt_value(argc, argv, "--quit-after-ms");
    if (qa) {
        guint ms = (guint)g_ascii_strtod(qa, NULL);
        g_timeout_add(ms, quit_after_cb, NULL);
    }
    /* strip fastdlp-specific options so GtkApplication does not reject them */
    {
        static const char *custom_opts[] = {
            "--demo-width", "--demo-height", "--demo-good", "--demo-slow",
            "--demo-bad", "--demo-extra", "--demo-extra2", "--demo-out", "--demo-preset", "--out", "--preset",
            "--muxer", "--venc", "--aenc", "--accel", "--quit-after-ms",
            "--quality", "--max-height", "--video-bitrate", "--audio-bitrate",
            "--run-url", "--run-queue", "--cancel-after", "--check-urls",
            "--check-combo", "--self-test-retry", NULL
        };
        GPtrArray *fargv = g_ptr_array_new();
        g_ptr_array_add(fargv, argv[0]);
        for (int i = 1; i < argc; i++) {
            gboolean skip = FALSE;
            for (int k = 0; custom_opts[k]; k++) {
                if (strcmp(argv[i], custom_opts[k]) == 0) {
                    skip = TRUE;
                    if (i + 1 < argc && argv[i+1][0] != '-') i++; /* skip value */
                    /* values that look like URLs start with http, handled above;
                       values starting with '-' are rare for our opts */
                    break;
                }
            }
            if (!skip) g_ptr_array_add(fargv, argv[i]);
        }
        g_ptr_array_add(fargv, NULL);
        int rc = g_application_run(G_APPLICATION(g_app), (int)fargv->len - 1,
                                   (char **)fargv->pdata);
        g_ptr_array_free(fargv, TRUE);
        g_object_unref(g_app);
        return rc;
    }
}
