#pragma once

#include <stdbool.h>
#include <stdint.h>

// Call state machine: IDLE / CALLING / RINGING / CONNECTED.
// main.c feeds it events (hook, PTT, radio messages, DFPlayer "track done", time)
// and it calls back through call_io_t to send messages and play sounds.

// Over-the-air message types (shared with the radio code in main.c).
typedef enum {
    MSG_RING = 1,     // "pick up!" (caller re-sends every second)
    MSG_PING,         // range/RSSI diagnostics, not used by the call logic
    MSG_ANSWER,       // callee picked up
    MSG_HANGUP,       // call is over (or "stop ringing, someone else answered")
    MSG_BUSY,         // reply to a RING while we're in another call
    MSG_TALK_START,   // PTT pressed while connected
    MSG_TALK_STOP,    // PTT released while connected
    MSG_ALIVE,        // keep-alive, sent every second while connected
    MSG_AUDIO,        // voice samples (voice.c), sent many times a second while PTT is held
                      // (add new types at the end so existing numbers never change)
} msg_type_t;

typedef enum {
    CALL_IDLE,
    CALL_CALLING,     // we rang everyone, waiting for an answer
    CALL_RINGING,     // someone is ringing us
    CALL_CONNECTED,
} call_state_t;

// Peers are identified by their index in SNAILS[] (main.c).
typedef struct {
    void (*send)(int peer, msg_type_t type);
    void (*play)(uint16_t track);   // plays /mp3/000n.mp3
    void (*stop)(void);
    const char *(*name)(int peer);
} call_io_t;

void call_init(const call_io_t *io, int self_idx, int num_snails, bool lifted);
void call_hook(bool lifted);                 // debounced hook change
void call_ptt(bool pressed);                 // debounced PTT change
void call_msg(int from, msg_type_t type);    // from = SNAILS[] index, -1 if unknown
void call_track_done(void);                  // DFPlayer finished a track
void call_tick(int ms);                      // call every loop pass with elapsed ms

// Read-only getters for the voice code (voice.c), which runs in other tasks.
// Thread safety: these read single int/bool/enum variables, which the ESP32 reads in one
// go, so a reader never sees a half-written value. A value can be up to one main-loop
// pass (~10 ms) out of date, and state and peer are two separate reads: right at hang-up
// you may see state CONNECTED but peer -1. Always check peer >= 0.
call_state_t call_get_state(void);
int call_get_peer(void);                     // SNAILS[] index of the peer, -1 if none
bool call_is_talking(void);                  // CONNECTED and our PTT is held
bool call_peer_is_talking(void);             // CONNECTED and the peer sent TALK_START

// Audio from the peer arrived (called from the WiFi task). Counts as "heard" for the
// keep-alive, so a call never times out in the middle of a long sentence.
void call_audio_heard(int from);
