#ifndef STRATUM_WATCH_H_
#define STRATUM_WATCH_H_

#include <stdbool.h>
#include <stdint.h>

typedef struct GlobalState GlobalState;

// How long we wait for any pool message after a share has been sent.
#define STRATUM_INFLIGHT_SILENCE_US (45ULL * 1000000ULL)
// Fallback when nothing is waiting (quiet high-diff / solo pools between blocks).
// TCP keepalive should usually catch a truly dead idle socket first (~90 s).
#define STRATUM_IDLE_SILENCE_US (15ULL * 60ULL * 1000000ULL)

// tune16: no in-flight counter (a pool reply with an unknown id could leave it
// stuck). Instead: "a share went out and nothing at all has come back since".
void stratum_watch_init(void);

void stratum_watch_note_rx(GlobalState *gs);
void stratum_watch_note_submit_sent(GlobalState *gs);
void stratum_watch_note_submit_resolved(GlobalState *gs);   // kept for callers; note_rx covers it
void stratum_watch_request_reconnect(GlobalState *gs, const char *why);
void stratum_watch_on_connect(GlobalState *gs);
void stratum_watch_on_disconnect(GlobalState *gs);   // tune17: bump session so queued shares go stale
bool stratum_watch_should_reconnect(GlobalState *gs);
// Connection number, bumped on every (re)connect. A share made on one
// connection is never sent on a later one (its job id is unknown there).
uint32_t stratum_watch_session(GlobalState *gs);

// Serialize socket writes (share submit) against close/destroy of the transport.
void stratum_watch_lock_tx(void);
void stratum_watch_unlock_tx(void);

#endif // STRATUM_WATCH_H_
