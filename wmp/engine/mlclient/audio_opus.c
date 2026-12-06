/*
 * audio_opus.c - Moonlight Common C audio renderer backed by ESPlusPlayer.
 * Opus is initially submitted compressed; a Tizen decoder rejection switches
 * the stream to bundled libopus decoding and PCM_S16LE. Dolby remains passthrough.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <pthread.h>
#include "opus_multistream.h"
#include "opus_eac3_transcoder.h"
#include "dolby_pcm_decoder.h"
#include "mlengine.h"

#include "Limelight.h"
#include "esplus_player.h"
#include "esplus_stats.h"
#include "mltrace.h"


#define ALOG(...) fprintf(stderr, "[audio] " __VA_ARGS__)
#define DOLBY_SAMPLE_RATE 48000u

static int s_sample_rate = 48000;
static int s_channel_count;
static int s_samples_per_frame = 240;
static unsigned char s_opus_head[21 + AUDIO_CONFIGURATION_MAX_CHANNEL_COUNT];
static uint32_t s_opus_head_size;
static int s_dolby;
static int s_dolby_passthrough_enabled;
static wmp_esplus_audio_mime_e s_dolby_mime;
static OpusMSDecoder *s_software_decoder;
static opus_int16 *s_software_pcm;
static int s_opus_fallback_available;
static int s_opus_software_active;
static int s_opus_fallback_failed;
static int s_opus_eac3_transcoding;
static int s_opus_eac3_failed;
static int s_opus_eac3_pts_initialized;
static int s_dolby_software_active;
static int s_audio_playback_mode = ML_ENGINE_AUDIO_PLAYBACK_DIRECT;
static uint64_t s_opus_eac3_next_pts_ns;

#define OPUS_MAX_FRAME_SAMPLES 5760

static pthread_mutex_t s_audio_lifecycle_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t s_audio_lifecycle_cond = PTHREAD_COND_INITIALIZER;
static int s_audio_accepting;
static int s_audio_rebuilding;
static int s_audio_closing;
static unsigned s_audio_active_producers;
static unsigned s_audio_rebuild_target_generation;
/* Bridges ar_decodePlay() to the immediately following metadata callback.
 * Use a POSIX thread-specific key rather than ELF thread-local storage:
 * libmlengine.so is loaded by ManualLoader, which does not support ELF TLS. */
static pthread_key_t s_audio_metadata_callback_key;
static pthread_once_t s_audio_metadata_callback_key_once = PTHREAD_ONCE_INIT;
static int s_audio_metadata_callback_key_status = -1;
static volatile uint64_t s_audio_metadata_callbacks_pending;
typedef void (*audio_sample_metadata_observer_t)(
    char *data, int len, const AUDIO_SAMPLE_METADATA *metadata);
static audio_sample_metadata_observer_t s_audio_metadata_observer;

void AudEsplus_SetAudioMetadataObserver(audio_sample_metadata_observer_t observer)
{
    __atomic_store_n(&s_audio_metadata_observer, observer, __ATOMIC_RELEASE);
}

static void audio_metadata_callback_key_create(void)
{
    s_audio_metadata_callback_key_status =
        pthread_key_create(&s_audio_metadata_callback_key, NULL);
}

static int audio_metadata_callback_pending_set(int pending)
{
    if (pthread_once(&s_audio_metadata_callback_key_once,
                     audio_metadata_callback_key_create) != 0 ||
        s_audio_metadata_callback_key_status != 0)
        return 0;

    return pthread_setspecific(s_audio_metadata_callback_key,
                               pending ? (void *)1 : NULL) == 0;
}

static int audio_metadata_callback_pending_get(void)
{
    if (pthread_once(&s_audio_metadata_callback_key_once,
                     audio_metadata_callback_key_create) != 0 ||
        s_audio_metadata_callback_key_status != 0)
        return 0;

    return pthread_getspecific(s_audio_metadata_callback_key) != NULL;
}


/*
 * ESPlus can reject an audio packet transiently while its feeder is not ready
 * or its input queue is full. Keep a bounded FIFO of owned packet copies and
 * retry it in order before submitting newer audio. The FIFO is drained by
 * subsequent audio callbacks; it never blocks the transport callback waiting
 * for ESPlus capacity.
 */
#define AUDIO_PENDING_MAX_PACKETS 128u
#define AUDIO_PENDING_MAX_BYTES (1024u * 1024u)
#define AUDIO_PENDING_RETRY_BUDGET 16u

typedef struct audio_pending_packet {
    wmp_esplus_packet_t packet;
    uint8_t *payload;
    uint32_t codec;
    struct audio_pending_packet *next;
} audio_pending_packet_t;

static pthread_mutex_t s_audio_pending_lock = PTHREAD_MUTEX_INITIALIZER;
static audio_pending_packet_t *s_audio_pending_head;
static audio_pending_packet_t *s_audio_pending_tail;
static unsigned s_audio_pending_count;
static size_t s_audio_pending_bytes;
static uint64_t s_audio_pending_rebase_pts_ns;

static uint64_t opus_monotonic_ns(void);

typedef struct {
    uint64_t session_start_ns;
    uint64_t first_input_ns;
    uint64_t last_report_ns;
    uint64_t input_packets;
    uint64_t input_bytes;
    uint64_t submit_attempts;
    uint64_t submit_successes;
    uint64_t submit_not_prepared;
    uint64_t submit_backpressure;
    uint64_t submit_other_failures;
    uint64_t retry_attempts;
    uint64_t retry_successes;
    uint64_t retry_not_prepared;
    uint64_t retry_backpressure;
    uint64_t queue_enqueued;
    uint64_t queue_dropped;
    uint64_t queue_cleared;
    uint64_t audio_sync_policy_rejected;
    uint64_t first_success_ms;
    unsigned max_queue_packets;
    size_t max_queue_bytes;
    int first_success_seen;
    int last_status;
    int last_raw_status;
} audio_fifo_diagnostics_t;

static audio_fifo_diagnostics_t s_audio_fifo_diag;

/* Lock-free SPSC trace queue: the audio receive callback only copies metadata
 * into this bounded ring. A dedicated worker performs all diagnostic I/O. */
#ifdef MLT_TRACE
#define AUDIO_SAMPLE_METADATA_TRACE_QUEUE_SIZE 2048u
#define AUDIO_SAMPLE_METADATA_TRACE_QUEUE_MASK (AUDIO_SAMPLE_METADATA_TRACE_QUEUE_SIZE - 1u)
typedef struct {
    uint16_t sequence_number;
    uint32_t rtp_timestamp;
    uint64_t receive_time_us;
    uint64_t recovery_time_us;
    int sample_length;
    unsigned origin;
} audio_sample_metadata_trace_entry_t;

static audio_sample_metadata_trace_entry_t
    s_audio_sample_metadata_trace_queue[AUDIO_SAMPLE_METADATA_TRACE_QUEUE_SIZE];
static volatile uint64_t s_audio_sample_metadata_trace_head;
static volatile uint64_t s_audio_sample_metadata_trace_tail;
static volatile uint64_t s_audio_sample_metadata_trace_dropped;
static volatile int s_audio_sample_metadata_trace_stop_requested;
static volatile int s_audio_sample_metadata_trace_active;
static pthread_t s_audio_sample_metadata_trace_thread;
typedef struct {
    volatile uint64_t attempted_total;
    volatile uint64_t enqueued_total;
    volatile uint64_t written_total;
    volatile uint64_t dropped_total;
    volatile uint64_t enqueued_by_origin[3];
    volatile uint64_t written_by_origin[3];
} audio_sample_metadata_trace_counters_t;
static audio_sample_metadata_trace_counters_t s_audio_sample_metadata_trace_counters;
#endif

/* Virtual 1x input-admission model; not ESPlus playback depth. */
#define AUDIO_SYNC_MARGIN_NS 100000000ull
typedef struct {
    int policy_enabled;
    int diagnostics_enabled;
    uint64_t first_input_ns;
    uint64_t last_report_ns;
    uint64_t estimated_end_ns;
    uint64_t packets;
    uint64_t hypothetical_accepted;
    uint64_t hypothetical_drops;
    uint64_t policy_accepted;
    uint64_t policy_dropped;
    uint64_t max_ahead_ns;
} audio_sync_diagnostics_t;

typedef struct {
    uint64_t elapsed_ms;
    uint64_t estimated_end_ms;
    uint64_t ahead_ms;
    uint64_t packets;
    uint64_t hypothetical_accepted;
    uint64_t hypothetical_drops;
    uint64_t policy_accepted;
    uint64_t policy_dropped;
    uint64_t max_ahead_ms;
} audio_sync_diagnostic_snapshot_t;

static audio_sync_diagnostics_t s_audio_sync_diag;
static int audio_sync_update_locked(
    uint64_t duration_ns, uint64_t now_ns,
    audio_sync_diagnostic_snapshot_t *snapshot, int *report);

static volatile int s_audio_codec_candidate;
static volatile int s_audio_codec_active;

static void audio_diag_reset_session(void)
{
    pthread_mutex_lock(&s_audio_pending_lock);
    memset(&s_audio_fifo_diag, 0, sizeof(s_audio_fifo_diag));
    s_audio_fifo_diag.session_start_ns = opus_monotonic_ns();
    s_audio_fifo_diag.last_status = -1;
    s_audio_fifo_diag.last_raw_status = -1;
    pthread_mutex_unlock(&s_audio_pending_lock);
}

static void audio_diag_record_input(uint32_t bytes)
{
    pthread_mutex_lock(&s_audio_pending_lock);
    if (s_audio_fifo_diag.first_input_ns == 0)
        s_audio_fifo_diag.first_input_ns = opus_monotonic_ns();
    ++s_audio_fifo_diag.input_packets;
    s_audio_fifo_diag.input_bytes += bytes;
    pthread_mutex_unlock(&s_audio_pending_lock);
}

/* Called with s_audio_pending_lock held, immediately after each ESPlus submit. */
static void audio_diag_record_submit_locked(wmp_esplus_submit_result_t result,
                                            int queued_retry)
{
    ++s_audio_fifo_diag.submit_attempts;
    if (queued_retry)
        ++s_audio_fifo_diag.retry_attempts;
    s_audio_fifo_diag.last_status = (int)result.status;
    s_audio_fifo_diag.last_raw_status = result.raw_status;
    switch (result.status) {
    case WMP_ESPLUS_SUBMIT_SUCCESS:
        ++s_audio_fifo_diag.submit_successes;
        if (queued_retry)
            ++s_audio_fifo_diag.retry_successes;
        if (!s_audio_fifo_diag.first_success_seen) {
            uint64_t now_ns = opus_monotonic_ns();
            uint64_t first_ns = s_audio_fifo_diag.first_input_ns;
            s_audio_fifo_diag.first_success_seen = 1;
            s_audio_fifo_diag.first_success_ms =
                first_ns && now_ns >= first_ns ? (now_ns - first_ns) / 1000000ull : 0;
        }
        break;
    case WMP_ESPLUS_SUBMIT_NOT_PREPARED:
        ++s_audio_fifo_diag.submit_not_prepared;
        if (queued_retry)
            ++s_audio_fifo_diag.retry_not_prepared;
        break;
    case WMP_ESPLUS_SUBMIT_BACKPRESSURE:
        ++s_audio_fifo_diag.submit_backpressure;
        if (queued_retry)
            ++s_audio_fifo_diag.retry_backpressure;
        break;
    default:
        ++s_audio_fifo_diag.submit_other_failures;
        break;
    }
}

static void audio_diag_report(int force)
{
    audio_fifo_diagnostics_t snapshot;
    uint64_t now_ns = opus_monotonic_ns();
    uint64_t session_ms;
    unsigned queued_packets;
    size_t queued_bytes;
    long long first_success_ms;
    long long first_input_ms;

    pthread_mutex_lock(&s_audio_pending_lock);
    if (s_audio_fifo_diag.session_start_ns == 0 ||
        (!force && s_audio_fifo_diag.last_report_ns != 0 &&
         now_ns - s_audio_fifo_diag.last_report_ns < 1000000000ull)) {
        pthread_mutex_unlock(&s_audio_pending_lock);
        return;
    }
    s_audio_fifo_diag.last_report_ns = now_ns;
    snapshot = s_audio_fifo_diag;
    queued_packets = s_audio_pending_count;
    queued_bytes = s_audio_pending_bytes;
    first_success_ms = snapshot.first_success_seen
        ? (long long)snapshot.first_success_ms : -1ll;
    first_input_ms = snapshot.first_input_ns >= snapshot.session_start_ns &&
        snapshot.first_input_ns != 0
        ? (long long)((snapshot.first_input_ns - snapshot.session_start_ns) / 1000000ull)
        : -1ll;
    pthread_mutex_unlock(&s_audio_pending_lock);

    session_ms = now_ns >= snapshot.session_start_ns
        ? (now_ns - snapshot.session_start_ns) / 1000000ull : 0;
    /* MLT_DIAG compiles out in native unit-test builds without MLT_TRACE. */
    (void)session_ms;
    (void)queued_packets;
    (void)queued_bytes;
    (void)first_success_ms;
    (void)first_input_ms;
    MLT_DIAG("audio_fifo flow session_ms=%llu input_packets=%llu input_bytes=%llu submit_attempts=%llu success=%llu not_prepared=%llu backpressure=%llu other_failures=%llu retry_attempts=%llu retry_success=%llu retry_not_prepared=%llu retry_backpressure=%llu",
        (unsigned long long)session_ms,
        (unsigned long long)snapshot.input_packets,
        (unsigned long long)snapshot.input_bytes,
        (unsigned long long)snapshot.submit_attempts,
        (unsigned long long)snapshot.submit_successes,
        (unsigned long long)snapshot.submit_not_prepared,
        (unsigned long long)snapshot.submit_backpressure,
        (unsigned long long)snapshot.submit_other_failures,
        (unsigned long long)snapshot.retry_attempts,
        (unsigned long long)snapshot.retry_successes,
        (unsigned long long)snapshot.retry_not_prepared,
        (unsigned long long)snapshot.retry_backpressure);
    MLT_DIAG("audio_fifo queue pending_packets=%u pending_bytes=%zu limit_packets=%u limit_bytes=%u retry_budget=%u peak_packets=%u peak_bytes=%zu enqueued=%llu dropped=%llu cleared=%llu audio_sync_policy_rejected=%llu first_input_ms=%lld first_success_ms=%lld last_status=%d last_raw=%d codec_candidate=%d codec_active=%d",
        queued_packets, queued_bytes,
        AUDIO_PENDING_MAX_PACKETS, (unsigned)AUDIO_PENDING_MAX_BYTES,
        AUDIO_PENDING_RETRY_BUDGET,
        snapshot.max_queue_packets, snapshot.max_queue_bytes,
        (unsigned long long)snapshot.queue_enqueued,
        (unsigned long long)snapshot.queue_dropped,
        (unsigned long long)snapshot.queue_cleared,
        (unsigned long long)snapshot.audio_sync_policy_rejected,
        first_input_ms, first_success_ms,
        snapshot.last_status, snapshot.last_raw_status,
        __atomic_load_n(&s_audio_codec_candidate, __ATOMIC_ACQUIRE),
        __atomic_load_n(&s_audio_codec_active, __ATOMIC_ACQUIRE));

}

#ifdef MLT_TRACE
static void *audio_sample_metadata_trace_worker(void *unused)
{
    static const char *const origins[] = { "RECEIVED", "FEC_RECOVERED", "PLC" };
    const struct timespec idle_delay = { 0, 1000000L };

    (void)unused;
    for (;;) {
        uint64_t tail = __atomic_load_n(&s_audio_sample_metadata_trace_tail, __ATOMIC_RELAXED);
        uint64_t head = __atomic_load_n(&s_audio_sample_metadata_trace_head, __ATOMIC_ACQUIRE);
        if (tail != head) {
            audio_sample_metadata_trace_entry_t entry =
                s_audio_sample_metadata_trace_queue[tail & AUDIO_SAMPLE_METADATA_TRACE_QUEUE_MASK];
            const char *origin = entry.origin < 3u ? origins[entry.origin] : "UNKNOWN";
            __atomic_store_n(&s_audio_sample_metadata_trace_tail, tail + 1u, __ATOMIC_RELEASE);
            MLT_DIAG("audio_sample_metadata origin=%s sequence=%u rtp_timestamp=%u receive_time_us=%llu recovery_time_us=%llu sample_length=%d",
                origin, (unsigned)entry.sequence_number, (unsigned)entry.rtp_timestamp,
                (unsigned long long)entry.receive_time_us,
                (unsigned long long)entry.recovery_time_us, entry.sample_length);
            __atomic_fetch_add(&s_audio_sample_metadata_trace_counters.written_total,
                               1ull, __ATOMIC_RELAXED);
            if (entry.origin < 3u)
                __atomic_fetch_add(&s_audio_sample_metadata_trace_counters.written_by_origin[entry.origin],
                                   1ull, __ATOMIC_RELAXED);
            continue;
        }

        if (__atomic_load_n(&s_audio_sample_metadata_trace_stop_requested, __ATOMIC_ACQUIRE))
            break;
        nanosleep(&idle_delay, NULL);
    }

    MLT_DIAG("audio_sample_metadata trace_stopped dropped=%llu",
        (unsigned long long)__atomic_load_n(&s_audio_sample_metadata_trace_dropped, __ATOMIC_RELAXED));
    return NULL;
}

static void audio_sample_metadata_trace_start(void)
{
    int result;

    __atomic_store_n(&s_audio_sample_metadata_trace_head, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&s_audio_sample_metadata_trace_tail, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&s_audio_sample_metadata_trace_dropped, 0, __ATOMIC_RELAXED);
    memset(&s_audio_sample_metadata_trace_counters, 0, sizeof(s_audio_sample_metadata_trace_counters));
    __atomic_store_n(&s_audio_metadata_callbacks_pending, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&s_audio_sample_metadata_trace_stop_requested, 0, __ATOMIC_RELAXED);
    result = pthread_create(&s_audio_sample_metadata_trace_thread, NULL,
                            audio_sample_metadata_trace_worker, NULL);
    if (result == 0) {
        __atomic_store_n(&s_audio_sample_metadata_trace_active, 1, __ATOMIC_RELEASE);
    } else {
        __atomic_store_n(&s_audio_sample_metadata_trace_active, 0, __ATOMIC_RELEASE);
        ALOG("audio metadata trace worker unavailable: pthread_create=%d\n", result);
    }
}

static void audio_sample_metadata_trace_stop(void)
{
    if (!__atomic_load_n(&s_audio_sample_metadata_trace_active, __ATOMIC_ACQUIRE))
        return;

    __atomic_store_n(&s_audio_sample_metadata_trace_stop_requested, 1, __ATOMIC_RELEASE);
    pthread_join(s_audio_sample_metadata_trace_thread, NULL);
    __atomic_store_n(&s_audio_sample_metadata_trace_active, 0, __ATOMIC_RELEASE);
    MLT_DIAG("audio_metadata_trace_summary attempted_total=%llu enqueued_total=%llu written_total=%llu dropped_total=%llu received_enqueued=%llu received_written=%llu fec_enqueued=%llu fec_written=%llu plc_enqueued=%llu plc_written=%llu",
        (unsigned long long)__atomic_load_n(&s_audio_sample_metadata_trace_counters.attempted_total, __ATOMIC_RELAXED),
        (unsigned long long)__atomic_load_n(&s_audio_sample_metadata_trace_counters.enqueued_total, __ATOMIC_RELAXED),
        (unsigned long long)__atomic_load_n(&s_audio_sample_metadata_trace_counters.written_total, __ATOMIC_RELAXED),
        (unsigned long long)__atomic_load_n(&s_audio_sample_metadata_trace_counters.dropped_total, __ATOMIC_RELAXED),
        (unsigned long long)__atomic_load_n(&s_audio_sample_metadata_trace_counters.enqueued_by_origin[0], __ATOMIC_RELAXED),
        (unsigned long long)__atomic_load_n(&s_audio_sample_metadata_trace_counters.written_by_origin[0], __ATOMIC_RELAXED),
        (unsigned long long)__atomic_load_n(&s_audio_sample_metadata_trace_counters.enqueued_by_origin[1], __ATOMIC_RELAXED),
        (unsigned long long)__atomic_load_n(&s_audio_sample_metadata_trace_counters.written_by_origin[1], __ATOMIC_RELAXED),
        (unsigned long long)__atomic_load_n(&s_audio_sample_metadata_trace_counters.enqueued_by_origin[2], __ATOMIC_RELAXED),
        (unsigned long long)__atomic_load_n(&s_audio_sample_metadata_trace_counters.written_by_origin[2], __ATOMIC_RELAXED));
}

static void audio_sample_metadata_trace_enqueue(const AUDIO_SAMPLE_METADATA *metadata,
                                                int sample_length)
{
    uint64_t head, tail;
    audio_sample_metadata_trace_entry_t *entry;

    if (!__atomic_load_n(&s_audio_sample_metadata_trace_active, __ATOMIC_ACQUIRE))
        return;

    __atomic_fetch_add(&s_audio_sample_metadata_trace_counters.attempted_total,
                       1ull, __ATOMIC_RELAXED);
    head = __atomic_load_n(&s_audio_sample_metadata_trace_head, __ATOMIC_RELAXED);
    tail = __atomic_load_n(&s_audio_sample_metadata_trace_tail, __ATOMIC_ACQUIRE);
    if (head - tail >= AUDIO_SAMPLE_METADATA_TRACE_QUEUE_SIZE) {
        __atomic_fetch_add(&s_audio_sample_metadata_trace_dropped, 1ull, __ATOMIC_RELAXED);
        __atomic_fetch_add(&s_audio_sample_metadata_trace_counters.dropped_total,
                           1ull, __ATOMIC_RELAXED);
        return;
    }

    entry = &s_audio_sample_metadata_trace_queue[head & AUDIO_SAMPLE_METADATA_TRACE_QUEUE_MASK];
    entry->sequence_number = metadata->sequenceNumber;
    entry->rtp_timestamp = metadata->rtpTimestamp;
    entry->receive_time_us = metadata->receiveTimeUs;
    entry->recovery_time_us = metadata->recoveryTimeUs;
    entry->sample_length = sample_length;
    entry->origin = (unsigned)metadata->origin;
    __atomic_fetch_add(&s_audio_sample_metadata_trace_counters.enqueued_total,
                       1ull, __ATOMIC_RELAXED);
    if (entry->origin < 3u)
        __atomic_fetch_add(&s_audio_sample_metadata_trace_counters.enqueued_by_origin[entry->origin],
                           1ull, __ATOMIC_RELAXED);
    __atomic_store_n(&s_audio_sample_metadata_trace_head, head + 1u, __ATOMIC_RELEASE);
}
#endif

static void audio_pending_clear(const char *reason)
{
    audio_pending_packet_t *entry;
    unsigned cleared_packets;
    size_t cleared_bytes;
    pthread_mutex_lock(&s_audio_pending_lock);
    cleared_packets = s_audio_pending_count;
    cleared_bytes = s_audio_pending_bytes;
    s_audio_fifo_diag.queue_cleared += cleared_packets;
    while ((entry = s_audio_pending_head) != NULL) {
        s_audio_pending_head = entry->next;
        free(entry->payload);
        free(entry);
    }
    s_audio_pending_tail = NULL;
    s_audio_pending_count = 0;
    s_audio_pending_bytes = 0;
    s_audio_pending_rebase_pts_ns = 0;
    pthread_mutex_unlock(&s_audio_pending_lock);
    /* reason and cleared_bytes are consumed only by the optional trace macro. */
    (void)reason;
    (void)cleared_bytes;
    if (cleared_packets != 0)
        MLT_DIAG("audio_fifo clear reason=%s packets=%u bytes=%zu",
                 reason ? reason : "unspecified", cleared_packets, cleared_bytes);
}

static int audio_pending_enqueue_locked(const wmp_esplus_packet_t *packet,
                                        uint32_t codec)
{
    audio_pending_packet_t *entry;
    if (!packet || !packet->data || packet->size == 0 ||
        s_audio_pending_count >= AUDIO_PENDING_MAX_PACKETS ||
        packet->size > AUDIO_PENDING_MAX_BYTES - s_audio_pending_bytes) {
        ++s_audio_fifo_diag.queue_dropped;
        ALOG("audio retry queue full; dropping newest packet (queued=%u bytes=%zu packet=%u)\n",
             s_audio_pending_count, s_audio_pending_bytes,
             packet ? packet->size : 0u);
        return -1;
    }
    entry = calloc(1, sizeof(*entry));
    if (!entry) {
        ++s_audio_fifo_diag.queue_dropped;
        ALOG("audio retry queue allocation failed; dropping packet\n");
        return -1;
    }
    entry->payload = malloc(packet->size);
    if (!entry->payload) {
        free(entry);
        ++s_audio_fifo_diag.queue_dropped;
        ALOG("audio retry queue payload allocation failed; dropping packet\n");
        return -1;
    }
    memcpy(entry->payload, packet->data, packet->size);
    entry->packet = *packet;
    entry->packet.data = entry->payload;
    entry->codec = codec;
    if (s_audio_pending_tail)
        s_audio_pending_tail->next = entry;
    else
        s_audio_pending_head = entry;
    s_audio_pending_tail = entry;
    ++s_audio_pending_count;
    s_audio_pending_bytes += packet->size;
    ++s_audio_fifo_diag.queue_enqueued;

    if (s_audio_pending_count > s_audio_fifo_diag.max_queue_packets)
        s_audio_fifo_diag.max_queue_packets = s_audio_pending_count;
    if (s_audio_pending_bytes > s_audio_fifo_diag.max_queue_bytes)
        s_audio_fifo_diag.max_queue_bytes = s_audio_pending_bytes;
    return 0;
}

static void audio_pending_pop_locked(void)
{
    audio_pending_packet_t *entry = s_audio_pending_head;
    if (!entry) return;
    s_audio_pending_head = entry->next;
    if (!s_audio_pending_head) s_audio_pending_tail = NULL;
    --s_audio_pending_count;
    s_audio_pending_bytes -= entry->packet.size;
    free(entry->payload);
    free(entry);
}

static void audio_pending_mark_submitted(const wmp_esplus_packet_t *packet,
                                         uint32_t codec)
{
    uint64_t next_pts;
    __atomic_store_n(&s_audio_codec_active, (int)codec, __ATOMIC_RELEASE);
    if (!packet || packet->pts_ns == 0 || packet->duration_ns == 0) return;
    next_pts = UINT64_MAX - packet->pts_ns < packet->duration_ns
        ? UINT64_MAX : packet->pts_ns + packet->duration_ns;
    if (next_pts > s_audio_pending_rebase_pts_ns)
        s_audio_pending_rebase_pts_ns = next_pts;
}

/* Called with the audio lifecycle producer reference held. */
static void audio_submit_or_queue(const wmp_esplus_packet_t *packet,
                                  uint32_t codec)
{
    unsigned attempts = 0;
    int current_available = 0;
    wmp_esplus_submit_result_t result;
    wmp_esplus_packet_t candidate;

    if (!packet || !packet->data || packet->size == 0) return;
    audio_sync_diagnostic_snapshot_t sync_snapshot;
    int sync_report = 0;
    int sync_admit = 1;
    pthread_mutex_lock(&s_audio_pending_lock);
    if (s_audio_sync_diag.policy_enabled || s_audio_sync_diag.diagnostics_enabled)
        sync_admit = audio_sync_update_locked(packet->duration_ns,
            opus_monotonic_ns(), &sync_snapshot, &sync_report);

    while (s_audio_pending_head && attempts < AUDIO_PENDING_RETRY_BUDGET) {
        audio_pending_packet_t *head = s_audio_pending_head;
        candidate = head->packet;
        if (candidate.pts_ns == 0 && s_audio_pending_rebase_pts_ns == 0)
            s_audio_pending_rebase_pts_ns = esplus_stream_clock_pts_ns();
        if (candidate.pts_ns == 0 && s_audio_pending_rebase_pts_ns == 0)
            break;
        if (candidate.pts_ns < s_audio_pending_rebase_pts_ns)
            candidate.pts_ns = s_audio_pending_rebase_pts_ns;

        result = esplus_submit(&candidate);
        audio_diag_record_submit_locked(result, 1);
        ++attempts;
        if (result.status == WMP_ESPLUS_SUBMIT_SUCCESS) {
            audio_pending_mark_submitted(&candidate, head->codec);
            audio_pending_pop_locked();
            continue;
        }
        if (result.status == WMP_ESPLUS_SUBMIT_BACKPRESSURE ||
            result.status == WMP_ESPLUS_SUBMIT_NOT_PREPARED)
            break;

        ++s_audio_fifo_diag.queue_dropped;
        ALOG("dropping queued audio packet after permanent submit failure status=%d raw=%d\n",
             (int)result.status, result.raw_status);
        audio_pending_pop_locked();
    }

    if (sync_admit) {
        if (!s_audio_pending_head && attempts < AUDIO_PENDING_RETRY_BUDGET) {
            candidate = *packet;
            if (candidate.pts_ns < s_audio_pending_rebase_pts_ns)
                candidate.pts_ns = s_audio_pending_rebase_pts_ns;
            result = esplus_submit(&candidate);
            audio_diag_record_submit_locked(result, 0);
            if (result.status == WMP_ESPLUS_SUBMIT_SUCCESS) {
                audio_pending_mark_submitted(&candidate, codec);
                current_available = 1;
            } else if (result.status == WMP_ESPLUS_SUBMIT_BACKPRESSURE ||
                       result.status == WMP_ESPLUS_SUBMIT_NOT_PREPARED) {
                current_available = audio_pending_enqueue_locked(&candidate, codec) == 0;
            } else {
                ++s_audio_fifo_diag.queue_dropped;
                ALOG("audio submit failed status=%d raw=%d\n",
                     (int)result.status, result.raw_status);
            }
        } else {
            candidate = *packet;
            if (candidate.pts_ns < s_audio_pending_rebase_pts_ns)
                candidate.pts_ns = s_audio_pending_rebase_pts_ns;
            current_available = audio_pending_enqueue_locked(&candidate, codec) == 0;
        }
    } else {
        ++s_audio_fifo_diag.audio_sync_policy_rejected;
    }

    pthread_mutex_unlock(&s_audio_pending_lock);
    if (sync_report) {
        int32_t video_depth = __atomic_load_n(&esplus_stats.depth_ms, __ATOMIC_RELAXED);
        int32_t audio_depth = __atomic_load_n(&esplus_stats.audio_depth_ms, __ATOMIC_RELAXED);
        int32_t audio_depth_aligned = __atomic_load_n(&esplus_stats.audio_depth_aligned_ms, __ATOMIC_RELAXED);
        (void)video_depth; (void)audio_depth; (void)audio_depth_aligned;
        MLT_DIAG("audio_sync sample elapsed_ms=%llu estimated_end_ms=%llu ahead_ms=%llu video_depth_ms=%d audio_depth_ms=%d audio_depth_aligned_ms=%d packets=%llu hypothetical_accepted=%llu hypothetical_drops=%llu policy_accepted=%llu policy_dropped=%llu max_ahead_ms=%llu margin_ms=100 policy_enabled=%d",
            (unsigned long long)sync_snapshot.elapsed_ms,
            (unsigned long long)sync_snapshot.estimated_end_ms,
            (unsigned long long)sync_snapshot.ahead_ms,
            video_depth, audio_depth, audio_depth_aligned,
            (unsigned long long)sync_snapshot.packets,
            (unsigned long long)sync_snapshot.hypothetical_accepted,
            (unsigned long long)sync_snapshot.hypothetical_drops,
            (unsigned long long)sync_snapshot.policy_accepted,
            (unsigned long long)sync_snapshot.policy_dropped,
            (unsigned long long)sync_snapshot.max_ahead_ms,
            s_audio_sync_diag.policy_enabled);
    }
    if (current_available)
        esplus_audio_preroll_record(packet->size, codec);
}

static uint64_t opus_monotonic_ns(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void audio_sync_diagnostic_reset(void)
{
    const char *policy = getenv("MLENGINE_AUDIO_SYNC");
    const char *diagnostics = getenv("MLENGINE_AUDIO_SYNC_DIAGNOSTICS");
    pthread_mutex_lock(&s_audio_pending_lock);
    memset(&s_audio_sync_diag, 0, sizeof(s_audio_sync_diag));
    s_audio_sync_diag.policy_enabled =
        policy && policy[0] == '1' && policy[1] == '\0';
    s_audio_sync_diag.diagnostics_enabled =
        diagnostics && diagnostics[0] == '1' && diagnostics[1] == '\0';
    pthread_mutex_unlock(&s_audio_pending_lock);
    MLT_DIAG("audio_sync configured enabled=%d diagnostics=%d margin_ms=100 model=virtual_input_1x",
        s_audio_sync_diag.policy_enabled, s_audio_sync_diag.diagnostics_enabled);
}

static void audio_sync_diagnostic_begin(void)
{
    uint64_t now_ns;
    if (!s_audio_sync_diag.policy_enabled &&
        !s_audio_sync_diag.diagnostics_enabled) return;
    now_ns = opus_monotonic_ns();
    pthread_mutex_lock(&s_audio_pending_lock);
    if (s_audio_sync_diag.first_input_ns == 0) {
        s_audio_sync_diag.first_input_ns = now_ns;
        s_audio_sync_diag.last_report_ns = now_ns;
    }
    pthread_mutex_unlock(&s_audio_pending_lock);
}

/* Called with s_audio_pending_lock held. Diagnostics alone are observational;
 * when both modes are enabled, hypothetical and effective decisions coincide. */
static int audio_sync_update_locked(
    uint64_t duration_ns, uint64_t now_ns,
    audio_sync_diagnostic_snapshot_t *snapshot, int *report)
{
    uint64_t elapsed_ns, ahead_ns, base_ns;
    int would_drop, admit;

    if (report) *report = 0;
    if ((!s_audio_sync_diag.policy_enabled &&
         !s_audio_sync_diag.diagnostics_enabled) ||
        s_audio_sync_diag.first_input_ns == 0 || duration_ns == 0)
        return 1;

    elapsed_ns = now_ns >= s_audio_sync_diag.first_input_ns
        ? now_ns - s_audio_sync_diag.first_input_ns : 0;
    ahead_ns = s_audio_sync_diag.estimated_end_ns > elapsed_ns
        ? s_audio_sync_diag.estimated_end_ns - elapsed_ns : 0;
    would_drop = ahead_ns > AUDIO_SYNC_MARGIN_NS;
    admit = !s_audio_sync_diag.policy_enabled || !would_drop;
    ++s_audio_sync_diag.packets;

    if (s_audio_sync_diag.diagnostics_enabled) {
        if (would_drop) ++s_audio_sync_diag.hypothetical_drops;
        else ++s_audio_sync_diag.hypothetical_accepted;
    }
    if (s_audio_sync_diag.policy_enabled) {
        if (would_drop) ++s_audio_sync_diag.policy_dropped;
        else ++s_audio_sync_diag.policy_accepted;
    }

    if (!would_drop) {
        base_ns = s_audio_sync_diag.estimated_end_ns > elapsed_ns
            ? s_audio_sync_diag.estimated_end_ns : elapsed_ns;
        s_audio_sync_diag.estimated_end_ns =
            UINT64_MAX - base_ns < duration_ns ? UINT64_MAX : base_ns + duration_ns;
        ahead_ns = s_audio_sync_diag.estimated_end_ns > elapsed_ns
            ? s_audio_sync_diag.estimated_end_ns - elapsed_ns : 0;
    }
    if (ahead_ns > s_audio_sync_diag.max_ahead_ns)
        s_audio_sync_diag.max_ahead_ns = ahead_ns;

    if (s_audio_sync_diag.diagnostics_enabled && snapshot &&
        s_audio_sync_diag.last_report_ns != 0 &&
        now_ns - s_audio_sync_diag.last_report_ns >= 1000000000ull) {
        s_audio_sync_diag.last_report_ns = now_ns;
        snapshot->elapsed_ms = elapsed_ns / 1000000ull;
        snapshot->estimated_end_ms = s_audio_sync_diag.estimated_end_ns / 1000000ull;
        snapshot->ahead_ms = ahead_ns / 1000000ull;
        snapshot->packets = s_audio_sync_diag.packets;
        snapshot->hypothetical_accepted = s_audio_sync_diag.hypothetical_accepted;
        snapshot->hypothetical_drops = s_audio_sync_diag.hypothetical_drops;
        snapshot->policy_accepted = s_audio_sync_diag.policy_accepted;
        snapshot->policy_dropped = s_audio_sync_diag.policy_dropped;
        snapshot->max_ahead_ms = s_audio_sync_diag.max_ahead_ns / 1000000ull;
        if (report) *report = 1;
    }
    return admit;
}

static void audio_sync_diagnostic_report_final(void)
{
    audio_sync_diagnostic_snapshot_t snapshot;
    int diagnostics_enabled, policy_enabled;
    pthread_mutex_lock(&s_audio_pending_lock);
    diagnostics_enabled = s_audio_sync_diag.diagnostics_enabled;
    policy_enabled = s_audio_sync_diag.policy_enabled;
    memset(&snapshot, 0, sizeof(snapshot));
    snapshot.packets = s_audio_sync_diag.packets;
    snapshot.hypothetical_accepted = s_audio_sync_diag.hypothetical_accepted;
    snapshot.hypothetical_drops = s_audio_sync_diag.hypothetical_drops;
    snapshot.policy_accepted = s_audio_sync_diag.policy_accepted;
    snapshot.policy_dropped = s_audio_sync_diag.policy_dropped;
    snapshot.max_ahead_ms = s_audio_sync_diag.max_ahead_ns / 1000000ull;
    pthread_mutex_unlock(&s_audio_pending_lock);
    if (diagnostics_enabled || policy_enabled)
        MLT_DIAG("audio_sync final packets=%llu hypothetical_accepted=%llu hypothetical_drops=%llu policy_accepted=%llu policy_dropped=%llu max_ahead_ms=%llu policy_enabled=%d diagnostics_enabled=%d",
            (unsigned long long)snapshot.packets,
            (unsigned long long)snapshot.hypothetical_accepted,
            (unsigned long long)snapshot.hypothetical_drops,
            (unsigned long long)snapshot.policy_accepted,
            (unsigned long long)snapshot.policy_dropped,
            (unsigned long long)snapshot.max_ahead_ms,
            policy_enabled, diagnostics_enabled);
}

static void opus_software_decoder_destroy(void)
{
    if (s_software_decoder) opus_multistream_decoder_destroy(s_software_decoder);
    s_software_decoder = NULL;
    free(s_software_pcm);
    s_software_pcm = NULL;
    s_opus_fallback_available = 0;
}

static void opus_software_decoder_init(const POPUS_MULTISTREAM_CONFIGURATION config)
{
    int error = OPUS_OK;
    size_t capacity;

    opus_software_decoder_destroy();
    if (!config) return;

    s_software_decoder = opus_multistream_decoder_create(
        config->sampleRate, config->channelCount, config->streams,
        config->coupledStreams, config->mapping, &error);
    if (!s_software_decoder || error != OPUS_OK) {
        ALOG("libopus fallback decoder initialization failed: %d\n", error);
        opus_software_decoder_destroy();
        return;
    }

    capacity = (size_t)OPUS_MAX_FRAME_SAMPLES * (size_t)config->channelCount;
    s_software_pcm = malloc(capacity * sizeof(*s_software_pcm));
    if (!s_software_pcm) {
        ALOG("libopus fallback PCM buffer allocation failed\n");
        opus_software_decoder_destroy();
        return;
    }
    s_opus_fallback_available = 1;
}

int AudEsplus_GetActiveAudioCodec(void)
{
    return __atomic_load_n(&s_audio_codec_active, __ATOMIC_ACQUIRE);
}

int AudEsplus_BeginAudioRebuild(void)
{
    pthread_mutex_lock(&s_audio_lifecycle_lock);
    if (s_audio_closing || s_audio_rebuilding) {
        pthread_mutex_unlock(&s_audio_lifecycle_lock);
        return 0;
    }
    s_audio_accepting = 0;
    s_audio_rebuilding = 1;
    /*
     * OPUS recovery closes the current player (+1 generation) and binds the
     * replacement player (+1 generation) before readiness can reopen audio.
     * Capture that exact replacement generation now; never derive the target
     * from the generation observed later by a readiness callback.
     */
    s_audio_rebuild_target_generation = esplus_player_generation() + 2u;
    while (s_audio_active_producers != 0 && !s_audio_closing)
        pthread_cond_wait(&s_audio_lifecycle_cond, &s_audio_lifecycle_lock);
    if (s_audio_closing) {
        s_audio_rebuilding = 0;
        s_audio_rebuild_target_generation = 0;
        pthread_cond_broadcast(&s_audio_lifecycle_cond);
        pthread_mutex_unlock(&s_audio_lifecycle_lock);
        return 0;
    }
    pthread_mutex_unlock(&s_audio_lifecycle_lock);
    audio_pending_clear("audio_rebuild");
    return 1;
}

void AudEsplus_EndAudioRebuild(unsigned generation)
{
    pthread_mutex_lock(&s_audio_lifecycle_lock);
    if (!s_audio_closing && s_audio_rebuilding &&
        generation == s_audio_rebuild_target_generation &&
        generation == esplus_player_generation()) {
        s_audio_rebuilding = 0;
        s_audio_accepting = 1;
        s_audio_rebuild_target_generation = 0;
        pthread_cond_broadcast(&s_audio_lifecycle_cond);
    }
    pthread_mutex_unlock(&s_audio_lifecycle_lock);
}

/* Consumed once per one-second statistics snapshot by the native host. */
uint32_t AudEsplus_TakeOpusSoftwareDecodeAverageUs(void)
{
    uint64_t window;
    uint32_t packets;

    if (AudEsplus_GetActiveAudioCodec() != 4) {
        __atomic_store_n(&esplus_stats.opus_decode_window, 0, __ATOMIC_RELAXED);
        return 0;
    }

    window = __atomic_exchange_n(&esplus_stats.opus_decode_window, 0, __ATOMIC_ACQ_REL);
    packets = (uint32_t)window;
    return packets ? (uint32_t)((window >> 32) / packets) : 0;
}


void AudEsplus_SetAudioPlaybackMode(int mode)
{
    if (mode < ML_ENGINE_AUDIO_PLAYBACK_DIRECT || mode > ML_ENGINE_AUDIO_PLAYBACK_DISABLED)
        mode = ML_ENGINE_AUDIO_PLAYBACK_DIRECT;
    s_audio_playback_mode = mode;
    dolby_pcm_decoder_cleanup();
    s_dolby_software_active = 0;
    opus_software_decoder_destroy();
    dolby_pcm_decoder_cleanup();
    s_dolby_software_active = 0;
    opus_eac3_transcoder_cleanup();
    s_opus_eac3_transcoding = 0;
    s_opus_software_active = 0;
    s_opus_eac3_failed = 0;
    s_opus_fallback_failed = 0;
}

void AudEsplus_SetDolbyPassthroughEnabled(int enabled)
{
    audio_pending_clear("passthrough_setting_change");
    s_dolby_passthrough_enabled = enabled != 0;
    s_dolby = 0;
    s_opus_head_size = 0;
    opus_software_decoder_destroy();
    dolby_pcm_decoder_cleanup();
    s_dolby_software_active = 0;
    opus_eac3_transcoder_cleanup();
    s_opus_eac3_transcoding = 0;
    s_opus_eac3_failed = 0;
    s_opus_eac3_pts_initialized = 0;
    s_opus_eac3_next_pts_ns = 0;
    s_opus_software_active = 0;
    s_opus_fallback_failed = 0;
    __atomic_store_n(&esplus_stats.opus_decode_window, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&esplus_stats.audio_input_channels, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&esplus_stats.audio_input_codec, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&esplus_stats.audio_transcode_latency_us, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&s_audio_codec_candidate, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_audio_codec_active, 0, __ATOMIC_RELEASE);
}

/* Build the standard OpusHead codec-private data, including the multistream
 * mapping supplied by Moonlight Common C for surround layouts. */
static int opus_head_build(const POPUS_MULTISTREAM_CONFIGURATION config)
{
    unsigned i;
    unsigned char family;
    size_t size;

    if (!config || config->sampleRate <= 0 || config->channelCount <= 0 ||
        config->channelCount > AUDIO_CONFIGURATION_MAX_CHANNEL_COUNT ||
        config->samplesPerFrame <= 0 || config->streams <= 0 ||
        config->coupledStreams < 0 || config->coupledStreams > config->streams ||
        config->streams + config->coupledStreams > 255)
        return -1;

    family = config->channelCount <= 2 ? 0 : 1;
    size = family == 0 ? 19u : 21u + (size_t)config->channelCount;
    if (size > sizeof(s_opus_head))
        return -1;

    memset(s_opus_head, 0, sizeof(s_opus_head));
    memcpy(s_opus_head, "OpusHead", 8);
    s_opus_head[8] = 1; /* OpusHead version */
    s_opus_head[9] = (unsigned char)config->channelCount;
    /* pre-skip and output gain are zero; input rate is informational. */
    s_opus_head[12] = (unsigned char)(config->sampleRate & 0xff);
    s_opus_head[13] = (unsigned char)((config->sampleRate >> 8) & 0xff);
    s_opus_head[14] = (unsigned char)((config->sampleRate >> 16) & 0xff);
    s_opus_head[15] = (unsigned char)((config->sampleRate >> 24) & 0xff);
    s_opus_head[18] = family;

    if (family == 0) {
        if ((config->channelCount == 1 &&
             (config->streams != 1 || config->coupledStreams != 0)) ||
            (config->channelCount == 2 &&
             (config->streams != 1 || config->coupledStreams != 1)))
            return -1;
    } else {
        s_opus_head[19] = (unsigned char)config->streams;
        s_opus_head[20] = (unsigned char)config->coupledStreams;
        for (i = 0; i < (unsigned)config->channelCount; ++i)
            s_opus_head[21 + i] = config->mapping[i];
    }

    s_opus_head_size = (uint32_t)size;
    s_sample_rate = config->sampleRate;
    s_channel_count = config->channelCount;
    s_samples_per_frame = config->samplesPerFrame;
    return 0;
}

static int ar_init(int audioConfig, const POPUS_MULTISTREAM_CONFIGURATION config,
                   void *context, int flags)
{
    wmp_esplus_audio_info_t info;
    int result;
    int channel_count = 0;

    (void)context;
    (void)flags;
    pthread_mutex_lock(&s_audio_lifecycle_lock);
    if (s_audio_active_producers != 0) {
        s_audio_accepting = 0;
        s_audio_closing = 1;
        pthread_mutex_unlock(&s_audio_lifecycle_lock);
        ALOG("audio renderer init rejected while previous producers remain active\n");
        return -1;
    }
    audio_pending_clear("renderer_init");
    audio_diag_reset_session();
    audio_sync_diagnostic_reset();
    s_audio_accepting = 1;
    s_audio_rebuilding = 0;
    s_audio_closing = 0;
    s_audio_rebuild_target_generation = 0;
    pthread_mutex_unlock(&s_audio_lifecycle_lock);
    MLT_DIAG("audio renderer init ENTER audio_config=0x%x", audioConfig);
    s_opus_head_size = 0;
    opus_software_decoder_destroy();
    dolby_pcm_decoder_cleanup();
    s_dolby_software_active = 0;
    opus_eac3_transcoder_cleanup();
    s_opus_eac3_transcoding = 0;
    s_opus_eac3_failed = 0;
    s_opus_eac3_pts_initialized = 0;
    s_opus_eac3_next_pts_ns = 0;
    s_opus_software_active = 0;
    s_opus_fallback_failed = 0;
    __atomic_store_n(&esplus_stats.opus_decode_window, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&s_audio_codec_candidate, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_audio_codec_active, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&esplus_stats.audio_codec, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&esplus_stats.audio_channels, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&esplus_stats.audio_sample_rate, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&esplus_stats.audio_bytes_received, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&esplus_stats.audio_input_channels, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&esplus_stats.audio_input_codec, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&esplus_stats.audio_transcode_latency_us, 0, __ATOMIC_RELAXED);

    s_dolby = LiIsAc3AudioNegotiated() || LiIsEac3AudioNegotiated();
    s_dolby_mime = LiIsEac3AudioNegotiated()
        ? WMP_ESPLUS_AUDIO_MIME_EAC3 : WMP_ESPLUS_AUDIO_MIME_AC3;
    __atomic_store_n(&esplus_stats.audio_input_codec,
        s_dolby ? (s_dolby_mime == WMP_ESPLUS_AUDIO_MIME_EAC3 ? 3u : 2u) : 1u,
        __ATOMIC_RELAXED);
    MLT_DIAG("audio renderer negotiated dolby=%d eac3=%d passthrough=%d", s_dolby,
             LiIsEac3AudioNegotiated(), s_dolby_passthrough_enabled);

    if (s_dolby) {
        channel_count = CHANNEL_COUNT_FROM_AUDIO_CONFIGURATION(audioConfig);
        if (channel_count <= 0 ||
            channel_count > AUDIO_CONFIGURATION_MAX_CHANNEL_COUNT) {
            MLT("Dolby audio init failed: invalid channel count %d", channel_count);
            esplus_audio_registration_complete(0);
            return -1;
        }
        s_sample_rate = DOLBY_SAMPLE_RATE;
        s_channel_count = channel_count;
        s_samples_per_frame = 1536;
    } else if (opus_head_build(config) != 0) {
        ALOG("invalid Opus multistream configuration\n");
        MLT("native Opus configuration rejected");
        esplus_audio_registration_complete(0);
        return -1;
    }

    /* Processed mode decodes whichever codec the host negotiated to PCM. */
    if (s_audio_playback_mode == ML_ENGINE_AUDIO_PLAYBACK_MOONLIGHT_PCM) {
        if (s_dolby) {
            if (dolby_pcm_decoder_init(LiIsEac3AudioNegotiated(), s_channel_count) != 0) {
                ALOG("FFmpeg Dolby-to-PCM decoder initialization failed\n");
                esplus_audio_registration_complete(0);
                return -1;
            }
            s_dolby_software_active = 1;
        } else {
            opus_software_decoder_init(config);
            if (!s_opus_fallback_available) {
                ALOG("libopus PCM decoder initialization failed\n");
                esplus_audio_registration_complete(0);
                return -1;
            }
            s_opus_software_active = 1;
        }
    }

    /* Direct mode must still deliver Dolby when the host falls back to Opus.
     * Never silently register Opus as the output while Dolby was requested. */
    if (s_audio_playback_mode == ML_ENGINE_AUDIO_PLAYBACK_DIRECT &&
        !s_dolby && s_dolby_passthrough_enabled) {
        if (opus_eac3_transcoder_init(config, s_channel_count) != 0) {
            ALOG("Cannot adapt the host Opus fallback to E-AC-3 for %d channels; refusing an Opus output while Dolby is requested\n",
                 s_channel_count);
            esplus_audio_registration_complete(0);
            return -1;
        }
        s_opus_eac3_transcoding = 1;
        MLT("OPUS -> E-AC-3 fallback selected: %d channels", s_channel_count);
    }

    MLT_DIAG("audio renderer calling esplus_create_open");
    if (!esplus_create_open()) {
        ALOG("ESPlus player unavailable during audio init\n");
        opus_eac3_transcoder_cleanup();
        s_opus_eac3_transcoding = 0;
        esplus_audio_registration_complete(0);
        return -1;
    }

    MLT_DIAG("audio renderer esplus_create_open RETURN player_ready=1");
    memset(&info, 0, sizeof(info));
    if (s_dolby_software_active || s_opus_software_active) {
        info.mime_type = WMP_ESPLUS_AUDIO_MIME_PCM_S16LE;
        info.channels = (uint32_t)s_channel_count;
        info.sample_rate = 48000;
    } else if (s_dolby) {
        info.mime_type = s_dolby_mime;
        info.channels = (uint32_t)channel_count;
        info.sample_rate = DOLBY_SAMPLE_RATE;
    } else if (s_opus_eac3_transcoding) {
        info.mime_type = WMP_ESPLUS_AUDIO_MIME_EAC3;
        info.bitrate = 640000;
        info.channels = (uint32_t)s_channel_count;
        info.sample_rate = DOLBY_SAMPLE_RATE;
    } else {
        info.codec_data = s_opus_head;
        info.codec_data_size = s_opus_head_size;
        info.mime_type = WMP_ESPLUS_AUDIO_MIME_OPUS;
        info.channels = (uint32_t)s_channel_count;
        info.sample_rate = (uint32_t)s_sample_rate;
    }

    MLT_DIAG("audio renderer calling esplus_set_audio_info mime=%d channels=%u rate=%u codec_data_size=%u",
             (int)info.mime_type, info.channels, info.sample_rate, info.codec_data_size);
    result = esplus_set_audio_info(&info);
    MLT_DIAG("audio renderer esplus_set_audio_info RETURN result=%d", result);
    MLT("audio stream registration %s -> %d",
        s_dolby
            ? (s_dolby_mime == WMP_ESPLUS_AUDIO_MIME_EAC3 ? "eac3" : "ac3")
            : (s_opus_eac3_transcoding ? "opus->eac3" : "opus"),
        result);
    if (result != 0 && s_opus_eac3_transcoding) {
        ALOG("ESPlus rejected E-AC-3 registration; refusing to fall back to OPUS because Dolby output was requested\n");
        opus_eac3_transcoder_cleanup();
        s_opus_eac3_transcoding = 0;
        esplus_audio_registration_complete(0);
        return -1;
    }
    if (result != 0) {
        ALOG("ESPlus audio stream registration failed: %d\n", result);
        opus_eac3_transcoder_cleanup();
        s_opus_eac3_transcoding = 0;
        esplus_audio_registration_complete(0);
        return -1;
    }

    if (!s_dolby && !s_opus_eac3_transcoding && !s_opus_fallback_available)
        opus_software_decoder_init(config);

    __atomic_store_n(&s_audio_codec_candidate,
        (s_dolby_software_active || s_opus_software_active) ? 4 :
            (s_dolby ? (s_dolby_mime == WMP_ESPLUS_AUDIO_MIME_EAC3 ? 3 : 2)
                     : (s_opus_eac3_transcoding ? 5 : 1)),
        __ATOMIC_RELEASE);
    __atomic_store_n(&esplus_stats.audio_codec,
        (s_dolby_software_active || s_opus_software_active) ? 4u :
            (s_dolby ? (s_dolby_mime == WMP_ESPLUS_AUDIO_MIME_EAC3 ? 3u : 2u)
                     : (s_opus_eac3_transcoding ? 5u : 1u)),
        __ATOMIC_RELAXED);
    __atomic_store_n(&esplus_stats.audio_channels, (uint32_t)s_channel_count, __ATOMIC_RELAXED);
    __atomic_store_n(&esplus_stats.audio_sample_rate,
        s_opus_eac3_transcoding ? DOLBY_SAMPLE_RATE : (uint32_t)s_sample_rate,
        __ATOMIC_RELAXED);
    if (s_opus_eac3_transcoding)
        __atomic_store_n(&esplus_stats.audio_input_channels, (uint32_t)s_channel_count, __ATOMIC_RELAXED);

#ifdef MLT_TRACE
    /* Start the optional trace worker before audio callbacks can be delivered. */
    audio_sample_metadata_trace_start();
#endif

    /* This is the lifecycle barrier: prepare_async cannot run before this. */
    MLT_DIAG("audio renderer audio_registration_complete ENTER success=1");
    esplus_audio_registration_complete(1);
    MLT_DIAG("audio renderer audio_registration_complete RETURN");

    if (s_dolby_software_active)
        ALOG("registered Dolby-to-PCM output: %d channels at 48 kHz\n", s_channel_count);
    else if (s_opus_software_active)
        ALOG("registered libopus-to-PCM output: %d channels at %d Hz\n", s_channel_count, s_sample_rate);
    else if (s_dolby)
        ALOG("registered %s passthrough: %d channels at %u Hz\n",
             s_dolby_mime == WMP_ESPLUS_AUDIO_MIME_EAC3 ? "E-AC-3" : "AC-3",
             channel_count, DOLBY_SAMPLE_RATE);
    else if (s_opus_eac3_transcoding)
        ALOG("registered E-AC-3 software output from OPUS: %d channels at 48 kHz\n",
             s_channel_count);
    else
        ALOG("registered native Opus: %d Hz, %d channels, %d samples/frame\n",
             s_sample_rate, s_channel_count, s_samples_per_frame);
    return 0;
}

static void ar_start(void) {}

static void ar_stop(void)
{
    pthread_mutex_lock(&s_audio_lifecycle_lock);
    s_audio_accepting = 0;
    s_audio_rebuilding = 0;
    s_audio_rebuild_target_generation = 0;
    s_audio_closing = 1;
    pthread_cond_broadcast(&s_audio_lifecycle_cond);
    pthread_mutex_unlock(&s_audio_lifecycle_lock);
}

static void ar_cleanup(void)
{
    const struct timespec metadata_drain_delay = { 0, 1000000L };
    pthread_mutex_lock(&s_audio_lifecycle_lock);
    s_audio_accepting = 0;
    s_audio_rebuilding = 0;
    s_audio_rebuild_target_generation = 0;
    s_audio_closing = 1;
    pthread_cond_broadcast(&s_audio_lifecycle_cond);
    while (s_audio_active_producers != 0)
        pthread_cond_wait(&s_audio_lifecycle_cond, &s_audio_lifecycle_lock);
    pthread_mutex_unlock(&s_audio_lifecycle_lock);
    /* The legacy callback hands off a pending token to the immediately
     * following metadata callback. Wait without making that callback lock. */
    while (__atomic_load_n(&s_audio_metadata_callbacks_pending, __ATOMIC_ACQUIRE) != 0)
        nanosleep(&metadata_drain_delay, NULL);
#ifdef MLT_TRACE
    /* All metadata callbacks have exited; drain queued records before teardown. */
    audio_sample_metadata_trace_stop();
#endif
    audio_diag_report(1);
    audio_sync_diagnostic_report_final();
    audio_pending_clear("renderer_cleanup");

    s_dolby = 0;
    s_opus_head_size = 0;
    opus_software_decoder_destroy();
    dolby_pcm_decoder_cleanup();
    s_dolby_software_active = 0;
    opus_eac3_transcoder_cleanup();
    s_opus_eac3_transcoding = 0;
    s_opus_eac3_failed = 0;
    s_opus_eac3_pts_initialized = 0;
    s_opus_eac3_next_pts_ns = 0;
    s_opus_software_active = 0;
    s_opus_fallback_failed = 0;
    __atomic_store_n(&esplus_stats.opus_decode_window, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&s_audio_codec_candidate, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_audio_codec_active, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&esplus_stats.audio_codec, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&esplus_stats.audio_channels, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&esplus_stats.audio_sample_rate, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&esplus_stats.audio_input_channels, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&esplus_stats.audio_transcode_latency_us, 0, __ATOMIC_RELAXED);
}

static void ar_decodePlay(char *data, int len)
{
    wmp_esplus_packet_t packet;
    uint64_t duration_ns;

    audio_metadata_callback_pending_set(0);
    if (!data || len <= 0) return;

    pthread_mutex_lock(&s_audio_lifecycle_lock);
    if (!s_audio_accepting || s_audio_rebuilding || s_audio_closing) {
        pthread_mutex_unlock(&s_audio_lifecycle_lock);
        return;
    }
    ++s_audio_active_producers;
    audio_metadata_callback_pending_set(1);
    pthread_mutex_unlock(&s_audio_lifecycle_lock);

    audio_diag_record_input((uint32_t)len);
    audio_sync_diagnostic_begin();
    if (s_opus_fallback_failed) goto producer_done;

    if (__atomic_load_n(&esplus_performance_stats_enabled, __ATOMIC_ACQUIRE))
        __atomic_fetch_add(&esplus_stats.audio_bytes_received, (uint64_t)len, __ATOMIC_RELAXED);

    if (!s_dolby && !s_opus_eac3_transcoding && !s_opus_software_active && esplus_opus_fallback_ready()) {
        if (!s_opus_fallback_available || !s_software_decoder || !s_software_pcm) {
            if (!s_opus_fallback_failed) {
                s_opus_fallback_failed = 1;
                ALOG("OPUS rejected by ESPlus and libopus fallback is unavailable\n");
                LiReportVideoRendererError();
            }
            goto producer_done;
        }

        /* The ESPlus recovery worker has already rebuilt and registered the
         * new player with PCM. Switch to software here, outside the native
         * ESPlus callback and without performing teardown on this packet path. */
        /* Discard compressed packets belonging to the rejected player before PCM takes over. */
        audio_pending_clear("opus_to_pcm_fallback");
        s_opus_software_active = 1;
        __atomic_store_n(&esplus_stats.opus_decode_window, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&s_audio_codec_candidate, 4, __ATOMIC_RELEASE);
        __atomic_store_n(&s_audio_codec_active, 4, __ATOMIC_RELEASE);
        __atomic_store_n(&esplus_stats.audio_codec, 4, __ATOMIC_RELAXED);
        __atomic_store_n(&esplus_stats.audio_channels, (uint32_t)s_channel_count, __ATOMIC_RELAXED);
        __atomic_store_n(&esplus_stats.audio_sample_rate, (uint32_t)s_sample_rate, __ATOMIC_RELAXED);
        ALOG("OPUS fallback active: libopus -> PCM_S16LE (%d channels, %d Hz)\n",
             s_channel_count, s_sample_rate);
    }

    if (s_dolby_software_active) {
        const int16_t *pcm = NULL;
        int samples = 0;
        if (dolby_pcm_decoder_process((const uint8_t *)data, len,
                __atomic_load_n(&esplus_performance_stats_enabled, __ATOMIC_ACQUIRE), &pcm, &samples) != 0) {
            ALOG("FFmpeg Dolby-to-PCM packet decode failed\n");
            LiReportVideoRendererError();
            goto producer_done;
        }
        if (samples <= 0 || pcm == NULL) goto producer_done;
        memset(&packet, 0, sizeof(packet));
        packet.type = WMP_ESPLUS_STREAM_AUDIO;
        packet.data = pcm;
        packet.size = (uint32_t)((size_t)samples * (size_t)s_channel_count * sizeof(*pcm));
        packet.duration_ns = (uint64_t)samples * 1000000000ull / 48000ull;
        packet.pts_ns = esplus_stream_clock_pts_ns();
        if (__atomic_load_n(&esplus_performance_stats_enabled, __ATOMIC_ACQUIRE))
            __atomic_store_n(&esplus_stats.audio_transcode_latency_us,
                dolby_pcm_decoder_average_latency_us(), __ATOMIC_RELAXED);
        audio_submit_or_queue(&packet, 4);
        goto producer_done;
    }

    if (s_opus_eac3_transcoding) {
        const uint8_t *encoded_data[8];
        int encoded_sizes[8];
        int encoded_count = 0;
        int frame_samples;
        int i;
        int collect_transcode_stats =
            __atomic_load_n(&esplus_performance_stats_enabled, __ATOMIC_ACQUIRE);
        if (s_opus_eac3_failed) goto producer_done;
        if (opus_eac3_transcoder_process((const uint8_t *)data, len,
                collect_transcode_stats, encoded_data, encoded_sizes, 8, &encoded_count) != 0) {
            s_opus_eac3_failed = 1;
            ALOG("FFmpeg OPUS -> E-AC-3 transcode failed; terminating the audio renderer\n");
            LiReportVideoRendererError();
            goto producer_done;
        }
        frame_samples = opus_eac3_transcoder_frame_samples();
        if (frame_samples <= 0) {
            s_opus_eac3_failed = 1;
            ALOG("FFmpeg E-AC-3 encoder returned an invalid frame size\n");
            LiReportVideoRendererError();
            goto producer_done;
        }
        if (collect_transcode_stats &&
            __atomic_load_n(&esplus_performance_stats_enabled, __ATOMIC_ACQUIRE))
            __atomic_store_n(&esplus_stats.audio_transcode_latency_us,
                opus_eac3_transcoder_average_latency_us(), __ATOMIC_RELAXED);
        for (i = 0; i < encoded_count; ++i) {
            memset(&packet, 0, sizeof(packet));
            packet.type = WMP_ESPLUS_STREAM_AUDIO;
            packet.data = encoded_data[i];
            packet.size = (uint32_t)encoded_sizes[i];
            packet.duration_ns = (uint64_t)frame_samples * 1000000000ull / DOLBY_SAMPLE_RATE;
            if (!s_opus_eac3_pts_initialized) {
                s_opus_eac3_next_pts_ns = esplus_stream_clock_pts_ns();
                s_opus_eac3_pts_initialized = s_opus_eac3_next_pts_ns != 0;
            }
            packet.pts_ns = s_opus_eac3_pts_initialized
                ? s_opus_eac3_next_pts_ns : 0;
            if (s_opus_eac3_pts_initialized)
                s_opus_eac3_next_pts_ns += packet.duration_ns;
            audio_submit_or_queue(&packet, 5);
        }
        goto producer_done;
    }

    if (s_opus_software_active) {
        int measure_decode = __atomic_load_n(&esplus_performance_stats_enabled, __ATOMIC_ACQUIRE);
        uint64_t decode_start_ns = measure_decode ? opus_monotonic_ns() : 0;
        int samples = opus_multistream_decode(
            s_software_decoder, (const unsigned char *)data, len,
            s_software_pcm, OPUS_MAX_FRAME_SAMPLES, 0);
        uint64_t decode_end_ns = measure_decode ? opus_monotonic_ns() : 0;
        if (samples <= 0) {
            ALOG("libopus packet decode failed: %d\n", samples);
            goto producer_done;
        }
        if (decode_start_ns != 0 && decode_end_ns >= decode_start_ns) {
            uint64_t elapsed_us = (decode_end_ns - decode_start_ns + 500ull) / 1000ull;
            if (elapsed_us > UINT32_MAX) elapsed_us = UINT32_MAX;
            /* One 64-bit atomic keeps the interval sum and sample count coherent. */
            __atomic_fetch_add(&esplus_stats.opus_decode_window,
                               (elapsed_us << 32) | 1ull, __ATOMIC_RELAXED);
        }

        memset(&packet, 0, sizeof(packet));
        packet.type = WMP_ESPLUS_STREAM_AUDIO;
        packet.data = s_software_pcm;
        packet.size = (uint32_t)((size_t)samples * (size_t)s_channel_count *
                                 sizeof(*s_software_pcm));
        packet.duration_ns = (uint64_t)samples * 1000000000ull /
                             (uint64_t)s_sample_rate;
        packet.pts_ns = esplus_stream_clock_pts_ns();
        audio_submit_or_queue(&packet, 4);
        goto producer_done;
    }

    duration_ns = s_dolby
        ? 32000000ull
        : (uint64_t)s_samples_per_frame * 1000000000ull /
          (uint64_t)(s_sample_rate > 0 ? s_sample_rate : 48000);
    memset(&packet, 0, sizeof(packet));
    packet.type = WMP_ESPLUS_STREAM_AUDIO;
    packet.data = data; /* original negotiated compressed packet; no PCM stage */
    packet.size = (uint32_t)len;
    packet.duration_ns = duration_ns;
    packet.pts_ns = esplus_stream_clock_pts_ns();
    audio_submit_or_queue(&packet,
        (uint32_t)__atomic_load_n(&s_audio_codec_candidate, __ATOMIC_ACQUIRE));
producer_done:
    audio_diag_report(0);
    if (audio_metadata_callback_pending_get())
        __atomic_fetch_add(&s_audio_metadata_callbacks_pending, 1ull, __ATOMIC_RELEASE);
    pthread_mutex_lock(&s_audio_lifecycle_lock);
    --s_audio_active_producers;
    if (s_audio_active_producers == 0)
        pthread_cond_broadcast(&s_audio_lifecycle_cond);
    pthread_mutex_unlock(&s_audio_lifecycle_lock);
}

/* The metadata callback completes the legacy callback's per-thread token
 * handoff and forwards metadata to an optional diagnostic observer. Trace
 * records remain fixed-size and are logged by the trace worker. */
static void ar_decodePlayWithMetadata(char *data, int len,
                                      const AUDIO_SAMPLE_METADATA *metadata)
{
    int pending = audio_metadata_callback_pending_get();
    audio_sample_metadata_observer_t observer;

    if (pending) {
#ifdef MLT_TRACE
        if (metadata)
            audio_sample_metadata_trace_enqueue(metadata, len);
#endif
    }

    /* Keep the token outstanding until both ESPlus bookkeeping and the
     * diagnostic observer have completed. */
    observer = __atomic_load_n(&s_audio_metadata_observer, __ATOMIC_ACQUIRE);
    if (observer)
        observer(data, len, metadata);

    if (pending) {
        audio_metadata_callback_pending_set(0);
        __atomic_fetch_sub(&s_audio_metadata_callbacks_pending, 1ull, __ATOMIC_RELEASE);
    }
}

void AudEsplus_FillCallbacks(PAUDIO_RENDERER_CALLBACKS callbacks)
{
    LiInitializeAudioCallbacks(callbacks);
    callbacks->init = ar_init;
    callbacks->start = ar_start;
    callbacks->stop = ar_stop;
    callbacks->cleanup = ar_cleanup;
    callbacks->decodeAndPlaySample = ar_decodePlay;
    callbacks->decodeAndPlaySampleWithMetadata = ar_decodePlayWithMetadata;
    callbacks->capabilities = CAPABILITY_DIRECT_SUBMIT;
    if (s_dolby_passthrough_enabled)
        callbacks->capabilities |= CAPABILITY_SUPPORTS_AC3_PASSTHROUGH;
}
