#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "Limelight.h"
#include "esplus_player.h"
#include "../engine/mlclient/esplus_stats.h"
#include "../engine/mlclient/audio_opus.c"

esplus_stats_t esplus_stats;
volatile int esplus_performance_stats_enabled;

/* audio_opus.c is compiled directly into this isolated WMP test translation
 * unit. Keep the preroll telemetry dependency local to the harness instead
 * of linking the full ESPlus player implementation into this test. */
unsigned esplus_player_generation(void) { return 0; }

void esplus_audio_preroll_record(uint32_t bytes, uint32_t codec)
{
    (void)bytes;
    (void)codec;
}

void ml_engine_notify_audio_ready(void) {}
void LiReportVideoRendererError(void) {}

static int g_fallback_ready, g_fallback_blocked, g_decode_samples, g_decode_channels;

static int g_transcoder_init_result, g_transcoder_init_calls, g_transcoder_init_channels;
static int g_transcoder_cleanup_calls;
static int g_dolby_decoder_init_calls, g_dolby_decoder_process_calls;
static int g_dolby_decoder_eac3, g_dolby_decoder_channels;
static int16_t g_fake_dolby_pcm[1536 * 8];
static unsigned char g_fake_eac3_packet[] = { 0x0b, 0x77, 0x01, 0x02, 0x03, 0x04 };

int opus_eac3_transcoder_init(const void *configuration, int channels)
{
    (void)configuration;
    g_transcoder_init_channels = channels;
    ++g_transcoder_init_calls;
    return g_transcoder_init_result;
}
int opus_eac3_transcoder_process(const uint8_t *data, int size, int collect_stats,
    const uint8_t **packet_data, int *packet_sizes,
    int packet_capacity, int *packet_count)
{
    (void)data; (void)size; (void)collect_stats;
    if (!packet_data || !packet_sizes || !packet_count || packet_capacity < 1)
        return -1;
    packet_data[0] = g_fake_eac3_packet;
    packet_sizes[0] = (int)sizeof(g_fake_eac3_packet);
    *packet_count = 1;
    return 0;
}
int opus_eac3_transcoder_frame_samples(void) { return 1536; }
uint32_t opus_eac3_transcoder_average_latency_us(void) { return 2300; }
void opus_eac3_transcoder_cleanup(void) { ++g_transcoder_cleanup_calls; }

int dolby_pcm_decoder_init(int eac3, int channels)
{
    ++g_dolby_decoder_init_calls;
    g_dolby_decoder_eac3 = eac3;
    g_dolby_decoder_channels = channels;
    return 0;
}
int dolby_pcm_decoder_process(const uint8_t *data, int size, int collect_stats,
    const int16_t **pcm, int *samples_per_channel)
{
    (void)data; (void)size; (void)collect_stats;
    ++g_dolby_decoder_process_calls;
    *pcm = g_fake_dolby_pcm;
    *samples_per_channel = 1536;
    return 0;
}
uint32_t dolby_pcm_decoder_average_latency_us(void) { return 1700; }
void dolby_pcm_decoder_cleanup(void) {}


int esplus_opus_fallback_ready(void) { return g_fallback_ready; }

OpusMSDecoder *opus_multistream_decoder_create(
    opus_int32 rate, int channels, int streams, int coupled,
    const unsigned char *mapping, int *error)
{
    (void)rate; (void)streams; (void)coupled; (void)mapping;
    g_decode_channels = channels;
    if (error) *error = OPUS_OK;
    return (OpusMSDecoder *)(uintptr_t)1;
}
void opus_multistream_decoder_destroy(OpusMSDecoder *decoder) { (void)decoder; }
int opus_multistream_decode(OpusMSDecoder *decoder, const unsigned char *data,
    opus_int32 length, opus_int16 *pcm, int frame_size, int decode_fec)
{
    size_t i, samples = (size_t)g_decode_samples;
    (void)decoder; (void)data; (void)length; (void)decode_fec;
    if (samples > (size_t)frame_size) return OPUS_BUFFER_TOO_SMALL;
    for (i = 0; i < samples * (size_t)g_decode_channels; ++i) pcm[i] = (opus_int16)i;
    return g_decode_samples;
}

static int g_ac3, g_eac3, g_submit_count, g_registration_result, g_audio_registered;
static int g_next_submit_status = -1;
static unsigned char g_submitted_first_byte[32];
static uint64_t g_submitted_pts[32];
static uint64_t g_clock_pts_ns;
static wmp_esplus_audio_info_t g_audio_info;
static wmp_esplus_packet_t g_last_packet;

/* Match AudioStream.c::submitAudioSample(): the metadata callback immediately
 * follows the legacy decode callback on the same thread. The routing tests do
 * not inspect metadata, so NULL is sufficient while still releasing the
 * lifecycle hand-off token owned by audio_opus.c. */
static void submit_audio_sample(PAUDIO_RENDERER_CALLBACKS callbacks,
                                char *data, int length)
{
    callbacks->decodeAndPlaySample(data, length);
    assert(callbacks->decodeAndPlaySampleWithMetadata != NULL);
    callbacks->decodeAndPlaySampleWithMetadata(data, length, NULL);
}

bool LiIsAc3AudioNegotiated(void) { return g_ac3 != 0; }
bool LiIsEac3AudioNegotiated(void) { return g_eac3 != 0; }
void LiInitializeAudioCallbacks(PAUDIO_RENDERER_CALLBACKS callbacks)
{ memset(callbacks, 0, sizeof(*callbacks)); }
int esplus_create_open(void) { return 1; }
int esplus_set_audio_info(const wmp_esplus_audio_info_t *info)
{
    uint32_t codec = 0;
    g_audio_info = *info;
    g_audio_registered = 1;
    if (g_registration_result == 0) {
        switch (info->mime_type) {
        case WMP_ESPLUS_AUDIO_MIME_OPUS: codec = 1; break;
        case WMP_ESPLUS_AUDIO_MIME_AC3: codec = 2; break;
        case WMP_ESPLUS_AUDIO_MIME_EAC3: codec = 3; break;
        case WMP_ESPLUS_AUDIO_MIME_PCM_S16LE: codec = 4; break;
        default: codec = 0; break;
        }
        __atomic_store_n(&esplus_stats.audio_codec, codec, __ATOMIC_RELAXED);
        __atomic_store_n(&esplus_stats.audio_channels, info->channels, __ATOMIC_RELAXED);
    }
    return g_registration_result;
}
void esplus_audio_registration_complete(int success)
{ if (success) assert(g_audio_registered); }
uint64_t esplus_stream_clock_pts_ns(void) { return g_clock_pts_ns; }
/* This isolated audio-routing harness controls the shared clock explicitly.
 * The lifecycle harness links esplus_player.c and tests the real clock start. */
void esplus_stream_clock_start(void)
{
    /* Model the real clock-start API: the first audio packet can establish
     * a non-zero shared-clock origin even when video has not arrived. */
    if (g_clock_pts_ns == 0) g_clock_pts_ns = 1;
}
wmp_esplus_submit_result_t esplus_submit(const wmp_esplus_packet_t *packet)
{
    wmp_esplus_submit_result_t result;
    if (g_fallback_blocked) {
        result.status = WMP_ESPLUS_SUBMIT_NOT_PREPARED;
        result.raw_status = 0;
        return result;
    }
    if (packet->pts_ns == 0) {
        result.status = WMP_ESPLUS_SUBMIT_NOT_PREPARED;
        result.raw_status = 0;
        return result;
    }
    if (g_next_submit_status >= 0) {
        result.status = (wmp_esplus_submit_status_e)g_next_submit_status;
        result.raw_status = result.status == WMP_ESPLUS_SUBMIT_BACKPRESSURE ? 3 : 0;
        g_next_submit_status = -1;
        if (result.status != WMP_ESPLUS_SUBMIT_SUCCESS)
            return result;
    }
    result.status = WMP_ESPLUS_SUBMIT_SUCCESS;
    result.raw_status = 4;
    g_last_packet = *packet;
    if (g_submit_count < (int)(sizeof(g_submitted_first_byte) / sizeof(g_submitted_first_byte[0]))) {
        g_submitted_first_byte[g_submit_count] =
            packet->size ? ((const unsigned char *)packet->data)[0] : 0;
        g_submitted_pts[g_submit_count] = packet->pts_ns;
    }
    ++g_submit_count;
    return result;
}

static void reset_capture(void)
{
    memset(&g_audio_info, 0, sizeof(g_audio_info));
    memset(&g_last_packet, 0, sizeof(g_last_packet));
    g_submit_count = 0;
    memset(g_submitted_first_byte, 0, sizeof(g_submitted_first_byte));
    memset(g_submitted_pts, 0, sizeof(g_submitted_pts));
    g_next_submit_status = -1;
    g_registration_result = 0;
    g_audio_registered = 0;
    g_clock_pts_ns = 0;
    g_fallback_ready = 0;
    g_fallback_blocked = 0;
    g_decode_samples = 480;
    g_decode_channels = 2;
    g_transcoder_init_result = 0;
    g_transcoder_init_calls = 0;
    g_transcoder_init_channels = 0;
    g_transcoder_cleanup_calls = 0;
    g_dolby_decoder_init_calls = 0;
    g_dolby_decoder_process_calls = 0;
    g_dolby_decoder_eac3 = 0;
    g_dolby_decoder_channels = 0;
}

typedef struct {
    int channels;
    int audio_configuration;
} audio_test_layout_t;

/* Exercise the layouts defined by Moonlight Common C. */
static const audio_test_layout_t g_audio_layouts[] = {
    { 2, AUDIO_CONFIGURATION_STEREO },
    { 6, AUDIO_CONFIGURATION_51_SURROUND },
    { 8, AUDIO_CONFIGURATION_71_SURROUND },
};

static void make_opus_config(OPUS_MULTISTREAM_CONFIGURATION *opus, int channels)
{
    int i;
    memset(opus, 0, sizeof(*opus));
    opus->sampleRate = 48000;
    opus->channelCount = channels;
    opus->samplesPerFrame = 480;
    if (channels == 1) {
        opus->streams = 1;
        opus->coupledStreams = 0;
    } else if (channels == 2) {
        opus->streams = 1;
        opus->coupledStreams = 1;
    } else if (channels == 6) {
        opus->streams = 4;
        opus->coupledStreams = 2;
    } else {
        assert(channels == 8);
        opus->streams = 5;
        opus->coupledStreams = 3;
    }
    for (i = 0; i < channels; ++i) opus->mapping[i] = (unsigned char)i;
}

static void test_dolby_passthrough(int eac3, const audio_test_layout_t *layout)
{
    AUDIO_RENDERER_CALLBACKS callbacks;
    OPUS_MULTISTREAM_CONFIGURATION opus;
    unsigned char frame[] = { 0x11, 0x22, 0x33, 0x44 };

    reset_capture();
    make_opus_config(&opus, layout->channels);
    g_ac3 = !eac3;
    g_eac3 = eac3;
    AudEsplus_SetDolbyPassthroughEnabled(1);
    AudEsplus_FillCallbacks(&callbacks);
    assert((callbacks.capabilities & CAPABILITY_SUPPORTS_AC3_PASSTHROUGH) != 0);
    assert(callbacks.init(layout->audio_configuration, &opus, NULL, 0) == 0);

    assert(g_transcoder_init_calls == 0);
    assert(g_audio_info.mime_type ==
        (eac3 ? WMP_ESPLUS_AUDIO_MIME_EAC3 : WMP_ESPLUS_AUDIO_MIME_AC3));
    assert(g_audio_info.codec_data == NULL && g_audio_info.codec_data_size == 0);
    assert(g_audio_info.channels == (uint32_t)layout->channels && g_audio_info.sample_rate == 48000);

    /* Host packets pass through as soon as ESPlus has registered the audio stream. */
    g_clock_pts_ns = 123456789ull;
    submit_audio_sample(&callbacks, (char *)frame, sizeof(frame));
    assert(g_submit_count == 1);
    assert(__atomic_load_n(&esplus_stats.audio_codec, __ATOMIC_RELAXED) == (eac3 ? 3u : 2u));
    assert(__atomic_load_n(&esplus_stats.audio_channels, __ATOMIC_RELAXED) == (uint32_t)layout->channels);
    assert(__atomic_load_n(&esplus_stats.audio_input_codec, __ATOMIC_RELAXED) == (eac3 ? 3u : 2u));
    assert(g_last_packet.type == WMP_ESPLUS_STREAM_AUDIO);
    assert(g_last_packet.data == frame && g_last_packet.size == sizeof(frame));
    assert(g_last_packet.pts_ns == 123456789ull);
    assert(g_last_packet.duration_ns == 32000000ull);
    assert(AudEsplus_GetActiveAudioCodec() == (eac3 ? 3 : 2));
    callbacks.cleanup();
}

static void test_dolby_to_pcm_when_moonlight_processing_is_selected(int eac3,
    const audio_test_layout_t *layout)
{
    AUDIO_RENDERER_CALLBACKS callbacks;
    OPUS_MULTISTREAM_CONFIGURATION opus;
    unsigned char frame[] = { 0x0b, 0x77, 0x01, 0x02, 0x03, 0x04 };

    reset_capture();
    make_opus_config(&opus, layout->channels);
    g_ac3 = !eac3;
    g_eac3 = eac3;
    AudEsplus_SetAudioPlaybackMode(ML_ENGINE_AUDIO_PLAYBACK_MOONLIGHT_PCM);
    AudEsplus_SetDolbyPassthroughEnabled(1);
    AudEsplus_FillCallbacks(&callbacks);
    assert((callbacks.capabilities & CAPABILITY_SUPPORTS_AC3_PASSTHROUGH) != 0);
    assert(callbacks.init(layout->audio_configuration, &opus, NULL, 0) == 0);

    assert(g_dolby_decoder_init_calls == 1);
    assert(g_dolby_decoder_eac3 == eac3);
    assert(g_dolby_decoder_channels == layout->channels);
    assert(g_audio_info.mime_type == WMP_ESPLUS_AUDIO_MIME_PCM_S16LE);
    assert(__atomic_load_n(&esplus_stats.audio_codec, __ATOMIC_RELAXED) == 4u);
    assert(__atomic_load_n(&esplus_stats.audio_channels, __ATOMIC_RELAXED) == (uint32_t)layout->channels);
    assert(__atomic_load_n(&esplus_stats.audio_input_codec, __ATOMIC_RELAXED) == (eac3 ? 3u : 2u));
    assert(g_audio_info.channels == (uint32_t)layout->channels);
    assert(g_audio_info.sample_rate == 48000);

    g_clock_pts_ns = 400000000ull;
    submit_audio_sample(&callbacks, (char *)frame, sizeof(frame));
    assert(g_dolby_decoder_process_calls == 1);
    assert(g_submit_count == 1);
    assert(g_last_packet.data == g_fake_dolby_pcm);
    assert(g_last_packet.data != frame);
    assert(g_last_packet.size == 1536u * (uint32_t)layout->channels * sizeof(int16_t));
    assert(g_last_packet.duration_ns == 32000000ull);
    assert(g_last_packet.pts_ns == 400000000ull);
    assert(AudEsplus_GetActiveAudioCodec() == 4);
    callbacks.cleanup();
    AudEsplus_SetAudioPlaybackMode(ML_ENGINE_AUDIO_PLAYBACK_DIRECT);
}

static void test_transient_audio_submit_retry_queue(const audio_test_layout_t *layout)
{
    AUDIO_RENDERER_CALLBACKS callbacks;
    OPUS_MULTISTREAM_CONFIGURATION opus;
    unsigned char first[] = { 0xa1, 0x02, 0x03, 0x04 };
    unsigned char second[] = { 0xb2, 0x02, 0x03, 0x04 };
    unsigned char third[] = { 0xc3, 0x02, 0x03, 0x04 };

    reset_capture();
    make_opus_config(&opus, layout->channels);
    g_ac3 = 0;
    g_eac3 = 1;
    AudEsplus_SetDolbyPassthroughEnabled(1);
    AudEsplus_FillCallbacks(&callbacks);
    assert(callbacks.init(layout->audio_configuration, &opus, NULL, 0) == 0);

    assert(g_audio_info.channels == (uint32_t)layout->channels);

    /* Without a shared-clock PTS, the first packet is retained as not prepared.
     * The next callback establishes a usable PTS, but its retry is backpressured. */
    g_clock_pts_ns = 0;
    g_next_submit_status = WMP_ESPLUS_SUBMIT_BACKPRESSURE;
    submit_audio_sample(&callbacks, (char *)first, sizeof(first));
    assert(g_submit_count == 0);
    first[0] = 0xee; /* The queued payload must own a copy of the transport buffer. */

    g_clock_pts_ns = 100000000ull;
    submit_audio_sample(&callbacks, (char *)second, sizeof(second));
    assert(g_submit_count == 0); /* FIFO head remains queued after transient backpressure. */

    /* Capacity returns: drain the FIFO in order, then submit the current packet. */
    g_clock_pts_ns = 132000000ull;
    submit_audio_sample(&callbacks, (char *)third, sizeof(third));
    assert(g_submit_count == 3);
    assert(g_submitted_first_byte[0] == 0xa1);
    assert(g_submitted_first_byte[1] == 0xb2);
    assert(g_submitted_first_byte[2] == 0xc3);
    assert(g_submitted_pts[0] == 100000000ull);
    assert(g_submitted_pts[1] == 132000000ull);
    assert(g_submitted_pts[2] == 164000000ull);
    callbacks.cleanup();
}

static void test_opus_passthrough(const audio_test_layout_t *layout)
{
    AUDIO_RENDERER_CALLBACKS callbacks;
    OPUS_MULTISTREAM_CONFIGURATION opus;
    unsigned char frame[] = { 0x51, 0x62, 0x73, 0x84 };

    reset_capture();
    make_opus_config(&opus, layout->channels);
    g_ac3 = 0;
    g_eac3 = 0;
    AudEsplus_SetDolbyPassthroughEnabled(0);
    AudEsplus_FillCallbacks(&callbacks);
    assert((callbacks.capabilities & CAPABILITY_DIRECT_SUBMIT) != 0);
    assert((callbacks.capabilities & CAPABILITY_SUPPORTS_AC3_PASSTHROUGH) == 0);
    assert(callbacks.init(layout->audio_configuration, &opus, NULL, 0) == 0);

    assert(g_audio_info.mime_type == WMP_ESPLUS_AUDIO_MIME_OPUS);
    assert(g_audio_info.channels == (uint32_t)layout->channels && g_audio_info.sample_rate == 48000);
    assert(g_audio_info.codec_data_size == (layout->channels == 2 ? 19u : 21u + (uint32_t)layout->channels));
    assert(memcmp(g_audio_info.codec_data, "OpusHead", 8) == 0);
    assert(((const unsigned char *)g_audio_info.codec_data)[9] == layout->channels);
    if (layout->channels == 2) {
        assert(((const unsigned char *)g_audio_info.codec_data)[18] == 0);
    } else {
        assert(((const unsigned char *)g_audio_info.codec_data)[18] == 1);
        assert(((const unsigned char *)g_audio_info.codec_data)[19] == opus.streams);
        assert(((const unsigned char *)g_audio_info.codec_data)[20] == opus.coupledStreams);
        for (int channel = 0; channel < layout->channels; ++channel)
            assert(((const unsigned char *)g_audio_info.codec_data)[21 + channel] == (unsigned char)channel);
    }

    g_clock_pts_ns = 987654321ull;
    submit_audio_sample(&callbacks, (char *)frame, sizeof(frame));
    assert(g_submit_count == 1);
    assert(g_last_packet.type == WMP_ESPLUS_STREAM_AUDIO);
    assert(g_last_packet.data == frame && g_last_packet.size == sizeof(frame));
    assert(g_last_packet.pts_ns == 987654321ull);
    assert(g_last_packet.duration_ns == 10000000ull);
    assert(AudEsplus_GetActiveAudioCodec() == 1);
    assert(__atomic_load_n(&esplus_stats.audio_input_codec, __ATOMIC_RELAXED) == 1u);
    callbacks.cleanup();
}

static void test_opus_to_eac3_when_dd_is_requested(const audio_test_layout_t *layout)
{
    AUDIO_RENDERER_CALLBACKS callbacks;
    OPUS_MULTISTREAM_CONFIGURATION opus;
    unsigned char frame[] = { 0x31, 0x42, 0x53, 0x64 };

    reset_capture();
    make_opus_config(&opus, layout->channels);
    g_ac3 = 0;
    g_eac3 = 0;
    AudEsplus_SetDolbyPassthroughEnabled(1);
    AudEsplus_FillCallbacks(&callbacks);
    assert((callbacks.capabilities & CAPABILITY_SUPPORTS_AC3_PASSTHROUGH) != 0);
    assert(callbacks.init(layout->audio_configuration, &opus, NULL, 0) == 0);

    /* DD is requested, but the host selected only OPUS: register software E-AC-3. */
    assert(g_transcoder_init_calls == 1);
    assert(g_transcoder_init_channels == layout->channels);
    assert(g_audio_info.mime_type == WMP_ESPLUS_AUDIO_MIME_EAC3);
    assert(g_audio_info.bitrate == 640000);
    assert(g_audio_info.channels == (uint32_t)layout->channels && g_audio_info.sample_rate == 48000);
    assert(g_audio_info.codec_data == NULL && g_audio_info.codec_data_size == 0);

    g_clock_pts_ns = 765432100ull;
    /* This assertion verifies the overlay-only transcode metric, so enable
     * performance-stat collection explicitly for this sample. */
    __atomic_store_n(&esplus_performance_stats_enabled, 1, __ATOMIC_RELEASE);
    submit_audio_sample(&callbacks, (char *)frame, sizeof(frame));
    __atomic_store_n(&esplus_performance_stats_enabled, 0, __ATOMIC_RELEASE);
    assert(g_submit_count == 1);
    assert(g_last_packet.data == g_fake_eac3_packet);
    assert(g_last_packet.size == sizeof(g_fake_eac3_packet));
    assert(g_last_packet.duration_ns == 32000000ull);
    assert(g_last_packet.pts_ns == 765432100ull);
    assert(AudEsplus_GetActiveAudioCodec() == 3);
    assert(__atomic_load_n(&esplus_stats.audio_input_codec, __ATOMIC_RELAXED) == 1u);
    assert(esplus_stats.audio_input_channels == (uint32_t)layout->channels);
    assert(esplus_stats.audio_transcode_latency_us == 2300);
    callbacks.cleanup();
    assert(g_transcoder_cleanup_calls >= 1);
}

static void test_opus_to_eac3_is_not_selected_when_dd_is_off(const audio_test_layout_t *layout)
{
    AUDIO_RENDERER_CALLBACKS callbacks;
    OPUS_MULTISTREAM_CONFIGURATION opus;

    reset_capture();
    make_opus_config(&opus, layout->channels);
    g_ac3 = 0;
    g_eac3 = 0;
    AudEsplus_SetDolbyPassthroughEnabled(0);
    AudEsplus_FillCallbacks(&callbacks);
    assert(callbacks.init(layout->audio_configuration, &opus, NULL, 0) == 0);
    assert(g_transcoder_init_calls == 0);
    assert(g_audio_info.mime_type == WMP_ESPLUS_AUDIO_MIME_OPUS);
    callbacks.cleanup();
}

static void test_opus_software_fallback(const audio_test_layout_t *layout)
{
    AUDIO_RENDERER_CALLBACKS callbacks;
    OPUS_MULTISTREAM_CONFIGURATION opus;
    unsigned char frame[] = { 0x21, 0x32, 0x43, 0x54 };

    reset_capture();
    make_opus_config(&opus, layout->channels);
    g_ac3 = 0;
    g_eac3 = 0;
    AudEsplus_SetDolbyPassthroughEnabled(0);
    AudEsplus_FillCallbacks(&callbacks);
    assert(callbacks.init(layout->audio_configuration, &opus, NULL, 0) == 0);

    g_clock_pts_ns = 20000000ull;

    /* Model the rejected native player while the independent recovery worker
     * is rebuilding it. ESPlus must reject further compressed submissions. */
    g_fallback_blocked = 1;
    submit_audio_sample(&callbacks, (char *)frame, sizeof(frame));
    assert(g_submit_count == 0);
    /* The active player has registered OPUS even though no packet has been
     * accepted yet; the overlay must report the registered track immediately. */
    assert(AudEsplus_GetActiveAudioCodec() == 1);

    /* Model successful registration by the recovery worker. The readiness
     * flag is published only after PCM_S16LE has been registered. */
    {
        wmp_esplus_audio_info_t pcm_info;
        memset(&pcm_info, 0, sizeof(pcm_info));
        pcm_info.mime_type = WMP_ESPLUS_AUDIO_MIME_PCM_S16LE;
        pcm_info.channels = (uint32_t)layout->channels;
        pcm_info.sample_rate = 48000;
        assert(esplus_set_audio_info(&pcm_info) == 0);
    }
    assert(g_audio_registered);
    assert(g_audio_info.mime_type == WMP_ESPLUS_AUDIO_MIME_PCM_S16LE);
    assert(g_audio_info.codec_data == NULL && g_audio_info.codec_data_size == 0);
    assert(g_audio_info.channels == (uint32_t)layout->channels);
    assert(g_audio_info.sample_rate == 48000);
    g_fallback_blocked = 0;
    g_fallback_ready = 1;

    submit_audio_sample(&callbacks, (char *)frame, sizeof(frame));

    assert(g_submit_count == 1);
    assert(__atomic_load_n(&esplus_stats.audio_codec, __ATOMIC_RELAXED) == 4u);
    assert(__atomic_load_n(&esplus_stats.audio_channels, __ATOMIC_RELAXED) == (uint32_t)layout->channels);
    assert(g_last_packet.type == WMP_ESPLUS_STREAM_AUDIO);
    assert(g_last_packet.data != frame);
    assert(g_last_packet.size == 480u * (uint32_t)layout->channels * sizeof(opus_int16));
    assert(g_last_packet.duration_ns == 10000000ull);
    assert(g_last_packet.pts_ns == 20000000ull);
    assert(AudEsplus_GetActiveAudioCodec() == 4);
    assert(__atomic_load_n(&esplus_stats.audio_input_codec, __ATOMIC_RELAXED) == 1u);

    callbacks.cleanup();
}

static void test_opus_to_eac3_unsupported_layout_rejects_audio(void)
{
    AUDIO_RENDERER_CALLBACKS callbacks;
    OPUS_MULTISTREAM_CONFIGURATION opus;
    const audio_test_layout_t *layout = &g_audio_layouts[2];

    reset_capture();
    make_opus_config(&opus, layout->channels);
    g_ac3 = 0;
    g_eac3 = 0;
    /* The production transcoder rejects layouts other than stereo and 5.1. */
    g_transcoder_init_result = -1;
    AudEsplus_SetDolbyPassthroughEnabled(1);
    AudEsplus_FillCallbacks(&callbacks);
    assert(callbacks.init(layout->audio_configuration, &opus, NULL, 0) == -1);
    assert(g_transcoder_init_calls == 1);
    assert(g_transcoder_init_channels == 8);
    /* Dolby was requested: never register native Opus as an implicit fallback. */
    assert(!g_audio_registered);
    assert(g_audio_info.mime_type == 0);
    assert(g_submit_count == 0);
    assert(AudEsplus_GetActiveAudioCodec() == 0);
}

int main(void)
{
    AUDIO_RENDERER_CALLBACKS callbacks;
    OPUS_MULTISTREAM_CONFIGURATION opus;
    size_t i;

    AudEsplus_SetDolbyPassthroughEnabled(0);
    AudEsplus_FillCallbacks(&callbacks);
    assert((callbacks.capabilities & CAPABILITY_DIRECT_SUBMIT) != 0);
    assert((callbacks.capabilities & CAPABILITY_SUPPORTS_AC3_PASSTHROUGH) == 0);

    make_opus_config(&opus, 2);
    reset_capture();
    g_ac3 = 0;
    g_eac3 = 0;
    g_registration_result = -1;
    assert(callbacks.init(AUDIO_CONFIGURATION_STEREO, &opus, NULL, 0) != 0);
    assert(g_submit_count == 0);

    for (i = 0; i < sizeof(g_audio_layouts) / sizeof(g_audio_layouts[0]); ++i) {
        const audio_test_layout_t *layout = &g_audio_layouts[i];
        test_dolby_passthrough(0, layout);
        test_dolby_passthrough(1, layout);
        if (layout->channels == 2 || layout->channels == 6) {
            test_dolby_to_pcm_when_moonlight_processing_is_selected(0, layout);
            test_dolby_to_pcm_when_moonlight_processing_is_selected(1, layout);
        }
        test_transient_audio_submit_retry_queue(layout);
        test_opus_passthrough(layout);
        test_opus_to_eac3_is_not_selected_when_dd_is_off(layout);
        test_opus_software_fallback(layout);
        if (layout->channels == 2 || layout->channels == 6)
            test_opus_to_eac3_when_dd_is_requested(layout);
    }
    test_opus_to_eac3_unsupported_layout_rejects_audio();
    puts("WMP audio passthrough tests passed (stereo, 5.1, 7.1).");
    return 0;
}
