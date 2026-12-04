#pragma once

#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

// Voice streaming over ESP-NOW (half-duplex, like a walkie-talkie).
//
// While a call is CONNECTED and our PTT is held, the mic task sends our voice to the
// peer as MSG_AUDIO packets. While the peer talks, its packets are queued and the
// playback task plays them on the amp (top speaker). The call state (connected? who is
// the peer? are we talking?) comes from the getters in call.h, so voice.c never
// changes the call state itself.
//
// Format on the air: 8 kHz, 16-bit signed mono PCM, VOICE_PKT_SAMPLES per packet.
// The mic and amp still run at 16 kHz (AUDIO_SAMPLE_RATE); voice.c converts.

#define VOICE_RATE         8000   // Hz, sample rate on the air (half of AUDIO_SAMPLE_RATE)
#define VOICE_PKT_SAMPLES  100    // 100 samples at 8 kHz = 12.5 ms per packet = 80 packets/s

// How main.c sends raw bytes to a peer (SNAILS[] index). Must not block for long.
typedef esp_err_t (*voice_send_fn)(int peer, const void *data, size_t len);

// Mic and amp must already be initialized (audio_mic_init / audio_amp_init).
// Starts the mic/send task and the playback task.
void voice_init(voice_send_fn send);

// Called from the ESP-NOW receive callback (WiFi task) for a MSG_AUDIO packet.
// Fast: checks the packet, copies it into a queue and returns. No printing.
void voice_on_packet(int from, const uint8_t *data, int len);

// Called from the ESP-NOW send callback when a send failed while we are talking,
// so audio failures are counted in the stats line instead of printed 80 times a second.
void voice_count_send_fail(void);
