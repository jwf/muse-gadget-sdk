/*
 * Speaks reply text with an external text-to-speech API (OpenAI's
 * /v1/audio/speech) and hands back the MP3 it returns, a chunk at a time,
 * for the session's existing MP3 decoder.
 *
 * One request at a time, fetched on its own task. Every call here is
 * non-blocking, so the session task can poll it from its loop. Starting a
 * new request or cancelling invalidates the one in flight: its bytes are
 * never returned.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    MUSE_TTS_IDLE,     /* nothing started, or cancelled */
    MUSE_TTS_RUNNING,  /* fetching; read what has arrived */
    MUSE_TTS_DONE,     /* the whole MP3 has arrived; read the rest */
    MUSE_TTS_FAILED,   /* the request failed; what was read is all there is */
} muse_tts_state_t;

/* True when TTS is compiled in and an API key is configured. */
bool muse_tts_available(void);

/* Starts speaking `text` (copied). False if unavailable or out of memory. */
bool muse_tts_start(const char *text);

/* Copies up to `len` bytes of MP3 that have arrived. Never blocks. */
size_t muse_tts_read(uint8_t *buf, size_t len);

/* The current request's state. Read it before draining with muse_tts_read:
 * once it says DONE, a read that returns 0 means the MP3 is complete. */
muse_tts_state_t muse_tts_state(void);

/* Drops the request in flight, if any. */
void muse_tts_cancel(void);

#ifdef __cplusplus
}
#endif
