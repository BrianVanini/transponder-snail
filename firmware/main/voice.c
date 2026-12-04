#include <stdio.h>
#include <stdbool.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "esp_now.h"
#include "call.h"
#include "audio.h"
#include "voice.h"

// How it works (see voice.h for the big picture):
//
//   TALKER:   mic (16 kHz) --[mic task: average pairs -> 8 kHz, 100 per packet]--> esp_now_send
//   LISTENER: on_recv (WiFi task) --[voice_on_packet: check + copy]--> rx queue
//             --[play task: jitter buffer, 8k -> 16k]--> amp (top speaker)
//
// Two tasks, so reading the mic and writing the amp never wait on each other.

#define MIC_BLOCK        (AUDIO_SAMPLE_RATE / 100)   // 10 ms of mic samples (160 at 16 kHz)
#define RX_QUEUE_LEN     16      // packets the listener can hold (16 x 12.5 ms = 200 ms)
#define PREBUFFER_PKTS   5       // wait for 5 packets (~60 ms) before playing: rides out
                                 // packets that arrive a bit late (radio "jitter")
#define UNDERRUN_WAIT_MS 50      // while playing, no packet for this long = ran dry
                                 // (the I2S DMA still holds up to ~90 ms of audio, so a
                                 // short wait doesn't cause a gap you can hear)
#define STATS_MS         1000    // print the stats line once a second
#define TASK_STACK       4096
#define TASK_PRIO        5       // above app_main (1), below the WiFi task (23)

// One audio packet on the air. Packed = no hidden padding bytes, same layout on every snail.
typedef struct __attribute__((packed)) {
    uint8_t type;                         // MSG_AUDIO (same first byte as every snail message)
    uint16_t seq;                         // +1 per packet, so the listener can count losses
    int16_t samples[VOICE_PKT_SAMPLES];   // 8 kHz, 16-bit signed mono
} audio_pkt_t;

// 1 + 2 + 200 = 203 bytes. ESP-NOW v1 allows at most 250 bytes per packet.
_Static_assert(sizeof(audio_pkt_t) <= ESP_NOW_MAX_DATA_LEN, "audio packet too big for ESP-NOW");

static voice_send_fn send_fn;
static QueueHandle_t rx_queue;   // items: int16_t[VOICE_PKT_SAMPLES]

// Stats. Each counter only ever goes up and has ONE writer task, so no locks are needed:
// the printer remembers the last values and prints the difference each second.
static volatile uint32_t st_sent;        // mic task
static volatile uint32_t st_fail_send;   // mic task (esp_now_send returned an error)
static volatile uint32_t st_fail_cb;     // WiFi task (on_send said FAILED)
static volatile uint32_t st_recv;        // WiFi task
static volatile uint32_t st_lost;        // WiFi task (sequence gaps + queue full)
static volatile uint32_t st_underruns;   // play task
static volatile uint32_t st_played;      // play task (packets written to the amp)
// Peak levels: the loudest |sample| (0..32768) in this stats period. Unlike the
// counters above, print_stats resets these to 0 each second. st_peak_sent is written
// by the mic task, so that reset can race with it and lose one update: fine for a
// diagnostic. (st_peak_played is written and reset in the play task, so no race.)
static volatile uint32_t st_peak_sent;   // mic task (8 kHz samples actually sent)
static volatile uint32_t st_peak_played; // play task (raw received samples sent to the amp)

// Receive side, only touched in the WiFi task.
static bool have_seq;
static uint16_t next_seq;
static int seq_from = -1;        // whose sequence numbers next_seq belongs to

void voice_count_send_fail(void) { st_fail_cb++; }

// ---------------------------------------------------------------------------
// Receive: runs in the WiFi task. Check, copy, return. No printf here.

void voice_on_packet(int from, const uint8_t *data, int len)
{
    if (rx_queue == NULL || len != (int)sizeof(audio_pkt_t)) return;
    // Only audio from the snail we are in a call with, and only while we listen
    // (half-duplex: anything that arrives while we talk is dropped).
    if (call_get_state() != CALL_CONNECTED || from < 0 || from != call_get_peer()) return;
    call_audio_heard(from);   // keep-alive: audio proves the peer is still there
    if (call_is_talking()) return;

    audio_pkt_t pkt;
    memcpy(&pkt, data, sizeof(pkt));   // copy first: 'data' may not be aligned for int16_t
    st_recv++;

    // Sequence numbers: a jump forward means packets went missing on the way.
    // (uint16_t wraps around after 65535; the subtraction handles that.)
    if (from != seq_from) {      // new peer (new call): start counting fresh
        have_seq = false;
        seq_from = from;
    }
    if (have_seq) {
        uint16_t gap = (uint16_t)(pkt.seq - next_seq);
        if (gap != 0 && gap < 1000) st_lost += gap;   // a huge "gap" = old/duplicate packet, ignore
    }
    have_seq = true;
    next_seq = pkt.seq + 1;

    if (xQueueSend(rx_queue, pkt.samples, 0) != pdTRUE) st_lost++;   // queue full: drop it
}

// ---------------------------------------------------------------------------
// Mic/send task: always reads the mic (so no old audio piles up in the I2S buffer),
// but only sends while we are talking in a call.

static void mic_task(void *arg)
{
    static int16_t block[MIC_BLOCK];
    static audio_pkt_t pkt = { .type = MSG_AUDIO };
    int fill = 0;          // samples already in pkt.samples
    uint16_t seq = 0;

    while (1) {
        size_t n = audio_mic_read(block, MIC_BLOCK);   // waits ~10 ms for the samples
        if (n == 0) {
            vTaskDelay(pdMS_TO_TICKS(10));              // mic missing: don't spin
            continue;
        }

        int peer = call_get_peer();
        if (!call_is_talking() || peer < 0) {
            fill = 0;                                   // drop any half-filled packet
            continue;
        }

        // 16 kHz -> 8 kHz: average each pair of samples. Averaging (instead of just
        // skipping every other sample) also filters out some hiss above 4 kHz.
        for (size_t i = 0; i + 1 < n; i += 2) {
            pkt.samples[fill++] = (int16_t)(((int32_t)block[i] + block[i + 1]) / 2);
            if (fill == VOICE_PKT_SAMPLES) {
                pkt.seq = seq++;
                // esp_now_send only queues the packet; it does not wait for the radio.
                // The result arrives later in on_send (main.c).
                if (send_fn(peer, &pkt, sizeof(pkt)) == ESP_OK) {
                    st_sent++;
                    uint32_t peak = st_peak_sent;
                    for (int k = 0; k < VOICE_PKT_SAMPLES; k++) {
                        int32_t v = pkt.samples[k];
                        uint32_t a = (uint32_t)(v < 0 ? -v : v);
                        if (a > peak) peak = a;
                    }
                    st_peak_sent = peak;
                } else {
                    st_fail_send++;
                }
                fill = 0;
            }
        }
    }
}

// ---------------------------------------------------------------------------
// Playback task: jitter buffer + 8 kHz -> 16 kHz + amp. Also prints the stats.

static void flush_rx(void)
{
    int16_t junk[VOICE_PKT_SAMPLES];
    while (xQueueReceive(rx_queue, junk, 0) == pdTRUE) { }
}

static void print_stats(void)
{
    static uint32_t last_sent, last_fail, last_recv, last_lost, last_under, last_played;
    uint32_t sent = st_sent, fail = st_fail_send + st_fail_cb;
    uint32_t recv = st_recv, lost = st_lost, under = st_underruns, played = st_played;

    uint32_t d_sent = sent - last_sent, d_fail = fail - last_fail, d_recv = recv - last_recv;
    uint32_t d_lost = lost - last_lost, d_under = under - last_under;
    uint32_t d_played = played - last_played;
    last_sent = sent; last_fail = fail; last_recv = recv; last_lost = lost; last_under = under;
    last_played = played;

    // Read and reset the peaks for the next period (racy for st_peak_sent, see above).
    uint32_t peak_sent = st_peak_sent, peak_played = st_peak_played;
    st_peak_sent = 0;
    st_peak_played = 0;

    // Only while someone is talking (or packets still moved this second).
    bool active = call_is_talking() || call_peer_is_talking() || d_sent || d_recv || d_fail;
    if (!active) return;
    printf("audio: sent %lu (failed %lu) recv %lu played %lu lost %lu underruns %lu"
           " | peak sent %lu played %lu\n",
           (unsigned long)d_sent, (unsigned long)d_fail, (unsigned long)d_recv,
           (unsigned long)d_played, (unsigned long)d_lost, (unsigned long)d_under,
           (unsigned long)peak_sent, (unsigned long)peak_played);
}

static void play_task(void *arg)
{
    static int16_t in[VOICE_PKT_SAMPLES];
    static int16_t out[VOICE_PKT_SAMPLES * 2];
    bool playing = false;   // false = collecting PREBUFFER_PKTS before we start
    int16_t prev = 0;       // last sample played, for smooth upsampling across packets
    TickType_t stats_at = xTaskGetTickCount();

    while (1) {
        if (xTaskGetTickCount() - stats_at >= pdMS_TO_TICKS(STATS_MS)) {
            stats_at = xTaskGetTickCount();
            print_stats();
        }

        // Not in a call, or we are talking ourselves: throw away anything queued.
        // We don't write to the amp at all; its DMA buffers clear themselves
        // (auto_clear_after_cb in audio.c), so it plays silence, not a buzz.
        if (call_get_state() != CALL_CONNECTED || call_is_talking()) {
            flush_rx();
            playing = false;
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }

        if (!playing) {
            if (uxQueueMessagesWaiting(rx_queue) < PREBUFFER_PKTS) {
                // The FreeRTOS tick is 10 ms (CONFIG_FREERTOS_HZ=100), so anything
                // under 10 ms rounds down to 0 ticks: the task would never sleep, hog
                // the CPU, and trip the watchdog. 10 ms is the shortest real wait.
                vTaskDelay(pdMS_TO_TICKS(10));
                continue;
            }
            playing = true;
            prev = 0;
        }

        if (xQueueReceive(rx_queue, in, pdMS_TO_TICKS(UNDERRUN_WAIT_MS)) != pdTRUE) {
            // Ran dry. If the peer has stopped talking (TALK_STOP), that's just the end
            // of what they said, not a glitch. Either way: go quiet and prebuffer again.
            if (call_peer_is_talking()) st_underruns++;
            playing = false;
            continue;
        }

        // 8 kHz -> 16 kHz: each received sample becomes two. The first is halfway
        // between the previous sample and this one (linear interpolation), which
        // sounds smoother than just repeating each sample twice.
        for (int i = 0; i < VOICE_PKT_SAMPLES; i++) {
            out[i * 2] = (int16_t)(((int32_t)prev + in[i]) / 2);
            out[i * 2 + 1] = in[i];
            prev = in[i];
        }
        // Blocks only once the I2S DMA buffers (~90 ms) are full, which paces us
        // at exactly the speaker's 16 kHz.
        audio_amp_write(out, VOICE_PKT_SAMPLES * 2);

        // Stats: packets played and their peak level (raw received samples).
        st_played++;
        uint32_t peak = st_peak_played;
        for (int i = 0; i < VOICE_PKT_SAMPLES; i++) {
            int32_t v = in[i];
            uint32_t a = (uint32_t)(v < 0 ? -v : v);
            if (a > peak) peak = a;
        }
        st_peak_played = peak;
    }
}

void voice_init(voice_send_fn send)
{
    send_fn = send;
    rx_queue = xQueueCreate(RX_QUEUE_LEN, sizeof(int16_t) * VOICE_PKT_SAMPLES);
    xTaskCreate(mic_task, "voice_mic", TASK_STACK, NULL, TASK_PRIO, NULL);
    xTaskCreate(play_task, "voice_play", TASK_STACK, NULL, TASK_PRIO, NULL);
}
