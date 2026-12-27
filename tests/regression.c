/* Exercise engine boundaries directly without requiring a display or network. */
#define main fastdlp_application_main
#include "../src/main.c"
#undef main

static void test_bounded_output(void)
{
    Job *job = job_new("https://example.com/media", &g_cur);
    char *noise = g_strnfill(1024 * 1024, 'x');
    job_log_append(job, noise);
    g_assert_cmpuint(job->log->len, <=, 8192);
    job->linebuf = g_string_new("");
    consume_output(job, noise, strlen(noise));
    g_assert_cmpuint(job->linebuf->len, <=, 16384);
    consume_output(job, "\xff\n", 2);
    g_assert_cmpuint(job->linebuf->len, ==, 0);
    g_assert_true(g_utf8_validate(job->log->str, -1, NULL));
    g_free(noise);
    g_jobs = g_list_remove(g_jobs, job);
    job_free(job);
}

static void test_log_tail(void)
{
    Job *job = job_new("https://example.com/media", &g_cur);
    for (int i = 0; i < 4000; i++) job_log_append(job, "diagnostic line");
    job_log_append(job, "ERROR: final diagnostic");
    g_assert_cmpuint(job->log->len, <=, 8192);
    g_assert_nonnull(strstr(job->log->str, "ERROR: final diagnostic"));
    char *reason = concise_reason(job, NULL);
    g_assert_cmpstr(reason, ==, "final diagnostic");
    g_free(reason);
    g_jobs = g_list_remove(g_jobs, job);
    job_free(job);
}

static void test_verification_cancel(void)
{
    Job *job = job_new("https://example.com/media", &g_cur);
    job->state = JOB_VERIFYING;
    job->proc = g_subprocess_new(G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE,
                                NULL, "sleep", "30", NULL);
    g_assert_nonnull(job->proc);
    g_subprocess_communicate_async(job->proc, NULL, NULL, on_verify_done, job);
    cancel_job(job);
    while (!job_is_terminal(job)) g_main_context_iteration(NULL, TRUE);
    g_assert_cmpint(job->state, ==, JOB_CANCELLED);
    g_assert_null(job->proc);
    g_assert_cmpuint(job->kill_id, ==, 0);
    g_jobs = g_list_remove(g_jobs, job);
    job_free(job);
}

static void test_cancel_waiting_probe(void)
{
    Job *job = job_new("https://example.com/media", &g_cur);
    job->state = JOB_CONVERTING;
    job->awaiting_probe = TRUE;
    cancel_job(job);
    g_assert_cmpint(job->state, ==, JOB_CANCELLED);
    g_assert_false(job->awaiting_probe);
    g_jobs = g_list_remove(g_jobs, job);
    job_free(job);
}

static void test_immediate_queue_failure(void)
{
    init_default_settings();
    g_free(g_cur.outdir); g_cur.outdir = g_strdup("/dev/null/unwritable");
    GList *urls = NULL;
    for (int i = 0; i < 1000; i++) urls = g_list_prepend(urls, "https://example.com/media");
    g_assert_cmpint(run_headless_jobs(urls), ==, 1);
    g_list_free(urls);
    g_list_free_full(g_jobs, (GDestroyNotify)job_free); g_jobs = NULL;
    settings_clear(&g_cur);
    g_headless = FALSE;
}

static void test_pcm_verification(void)
{
    char *dir = g_dir_make_tmp("fastdlp-regression-XXXXXX", NULL);
    g_assert_nonnull(dir);
    char *input_dir = g_build_filename(dir, "input", NULL);
    g_assert_cmpint(g_mkdir(input_dir, 0700), ==, 0);
    char *candidate = g_build_filename(input_dir, "audio.wav", NULL);
    char *args[] = { "ffmpeg", "-v", "error", "-f", "lavfi", "-i",
                     "sine=duration=0.05", "-c:a", "pcm_s16le", candidate, NULL };
    int status = -1;
    g_assert_true(g_spawn_sync(NULL, args, NULL, G_SPAWN_SEARCH_PATH |
        G_SPAWN_STDOUT_TO_DEV_NULL | G_SPAWN_STDERR_TO_DEV_NULL,
        NULL, NULL, NULL, NULL, &status, NULL));
    g_assert_true(g_spawn_check_wait_status(status, NULL));
    Settings settings = { .preset = PRESET_ORIGINAL, .outdir = dir };
    Job *job = job_new("https://example.com/audio.wav", &settings);
    job->downloaded_path = candidate;
    job->tmpdir = input_dir;
    job->state = JOB_VERIFYING;
    g_ffprobe = g_find_program_in_path("ffprobe");
    g_assert_nonnull(g_ffprobe);
    verify_and_finish(job, candidate);
    while (!job_is_terminal(job)) g_main_context_iteration(NULL, TRUE);
    g_assert_cmpint(job->state, ==, JOB_COMPLETED);
    g_assert_true(g_file_test(job->output_path, G_FILE_TEST_IS_REGULAR));
    g_jobs = g_list_remove(g_jobs, job);
    job_free(job);
    rm_rf(dir); g_free(dir);
    g_clear_pointer(&g_ffprobe, g_free);
}

static void test_quality_snapshot(void)
{
    Settings source = { .preset = PRESET_MP4_H264, .max_height = 4320,
                        .quality = 1, .video_kbps = 40000, .audio_kbps = 320 };
    Settings copy;
    settings_copy(&copy, &source);
    settings_apply_preset(&copy, PRESET_WEBM);
    g_assert_cmpint(copy.max_height, ==, 4320);
    g_assert_cmpint(copy.quality, ==, 1);
    g_assert_cmpint(copy.video_kbps, ==, 40000);
    g_assert_cmpint(copy.audio_kbps, ==, 320);
    char *format = download_format(&copy);
    g_assert_nonnull(strstr(format, "height<=?4320"));
    g_free(format);
    copy.max_height = 0;
    format = download_format(&copy);
    g_assert_null(strstr(format, "height<="));
    g_assert_nonnull(strstr(format, "+ba"));
    g_free(format);
    settings_apply_preset(&copy, PRESET_MP3);
    format = download_format(&copy);
    g_assert_cmpstr(format, ==, "bestaudio/best");
    g_free(format);
    settings_clear(&copy);
}

static void test_gui_settings_and_clear(void)
{
    discover_tools(); init_default_settings();
    g_gui = TRUE;
    /* Avoid background probes in this deterministic UI regression. */
    g_hw_vaapi = g_hw_nvenc = 0;
    GtkApplication *app = gtk_application_new("io.github.fastdlp.tests", G_APPLICATION_NON_UNIQUE);
    g_assert_true(g_application_register(G_APPLICATION(app), NULL, NULL));
    build_window(app);
    GtkWidget *header = gtk_window_get_titlebar(GTK_WINDOW(g_window));
    if (g_str_equal(G_OBJECT_TYPE_NAME(gtk_widget_get_display(g_window)), "GdkWaylandDisplay")) {
        if (g_getenv("HYPRLAND_INSTANCE_SIGNATURE")) {
            g_assert_false(gtk_window_get_decorated(GTK_WINDOW(g_window)));
            header = gtk_widget_get_first_child(gtk_window_get_child(GTK_WINDOW(g_window)));
        }
        g_assert_true(GTK_IS_HEADER_BAR(header));
    }
    else if (g_str_equal(G_OBJECT_TYPE_NAME(gtk_widget_get_display(g_window)), "GdkX11Display"))
        g_assert_null(header);
    g_assert_true(gtk_icon_theme_has_icon(
        gtk_icon_theme_get_for_display(gdk_display_get_default()), "io.github.fastdlp"));
    g_assert_cmpstr(gtk_window_get_icon_name(GTK_WINDOW(g_window)), ==, "io.github.fastdlp");
    g_assert_false(gtk_widget_get_sensitive(g_add_btn));
    g_assert_false(gtk_widget_get_visible(g_adv_box));
    gtk_text_buffer_set_text(g_buffer, "https://example.com/media\ninvalid", -1);
    g_assert_true(gtk_widget_get_sensitive(g_add_btn));
    add_links_from_editor();
    g_assert_cmpuint(g_list_length(g_jobs), ==, 1);
    Job *job = g_jobs->data;
    g_assert_cmpint(job->snap.preset, ==, PRESET_ORIGINAL);
    g_assert_cmpint(job->state, ==, JOB_QUEUED);
    g_assert_null(validate_settings(&job->snap));
    gtk_drop_down_set_selected(GTK_DROP_DOWN(g_format_dropdown), PRESET_MP3);
    g_assert_cmpint(job->snap.preset, ==, PRESET_ORIGINAL);
    g_signal_emit_by_name(g_apply_btn, "clicked");
    g_assert_cmpint(job->snap.preset, ==, PRESET_MP3);
    g_assert_true(job->snap.audio_only);
    cancel_job(job);
    g_assert_true(gtk_widget_get_sensitive(g_clear_btn));
    clear_finished(NULL, NULL);
    g_assert_null(g_jobs);
    g_assert_false(gtk_widget_get_sensitive(g_clear_btn));
    ensure_advanced_controls();
    /* A custom encoder edit must survive the format dropdown notification. */
    gtk_drop_down_set_selected(GTK_DROP_DOWN(g_format_dropdown), PRESET_MP4_H264);
    dropdown_set_by_value(g_venc_dropdown, g_venc_values, "h264_nvenc");
    g_assert_cmpint(g_cur.preset, ==, PRESET_CUSTOM);
    g_assert_cmpstr(g_cur.venc, ==, "h264_nvenc");
    g_assert_cmpstr(g_cur.aenc, ==, "aac");
    g_assert_cmpstr(g_cur.muxer, ==, "mp4");
    gtk_drop_down_set_selected(GTK_DROP_DOWN(g_quality_drops[0]), 1);
    gtk_drop_down_set_selected(GTK_DROP_DOWN(g_quality_drops[1]), 1);
    gtk_drop_down_set_selected(GTK_DROP_DOWN(g_quality_drops[2]), 5);
    gtk_drop_down_set_selected(GTK_DROP_DOWN(g_quality_drops[3]), 4);
    gtk_text_buffer_set_text(g_buffer, "https://example.com/high-resolution", -1);
    add_links_from_editor();
    job = g_jobs->data;
    g_assert_cmpint(job->snap.max_height, ==, 4320);
    g_assert_cmpint(job->snap.quality, ==, 1);
    g_assert_cmpint(job->snap.video_kbps, ==, 40000);
    g_assert_cmpint(job->snap.audio_kbps, ==, 320);
    gtk_drop_down_set_selected(GTK_DROP_DOWN(g_quality_drops[2]), 0);
    g_assert_cmpint(job->snap.video_kbps, ==, 40000);
    cancel_job(job); clear_finished(NULL, NULL);
    gtk_drop_down_set_selected(GTK_DROP_DOWN(g_format_dropdown), PRESET_ORIGINAL);
    g_assert_false(gtk_widget_get_sensitive(g_quality_drops[2]));
    gtk_drop_down_set_selected(GTK_DROP_DOWN(g_format_dropdown), PRESET_FLAC);
    g_assert_false(gtk_widget_get_sensitive(g_quality_drops[3]));
    gtk_window_destroy(GTK_WINDOW(g_window));
    g_object_unref(app);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    if (g_getenv("FASTDLP_TEST_GUI")) {
        gtk_init();
        g_test_add_func("/gui/settings-and-clear", test_gui_settings_and_clear);
        return g_test_run();
    }
    g_test_add_func("/engine/immediate-queue-failure", test_immediate_queue_failure);
    g_test_add_func("/engine/quality-snapshot", test_quality_snapshot);
    g_test_add_func("/engine/pcm-verification", test_pcm_verification);
    g_test_add_func("/engine/bounded-output", test_bounded_output);
    g_test_add_func("/engine/log-tail", test_log_tail);
    g_test_add_func("/engine/cancel-verification", test_verification_cancel);
    g_test_add_func("/engine/cancel-waiting-probe", test_cancel_waiting_probe);
    return g_test_run();
}
