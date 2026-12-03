// SPDX-License-Identifier: GPL-3.0-only
// pbs_session.h. Built with PBS's own stream defines (cmake/ps4.cmake), against its sources in .cache/deps/src.
#include "platform/ps4/pbs_session.h"
#include "platform/ps4/capture/capture.h"
#include "platform/ps4/capture/request.h"
#include "platform/ps4/system/firmware.h"
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <ps4/kernel.h>

#define PS_PBS_HEIGHT 720
#define PS_PBS_READ_LIMIT 0x200000  // PBS reads into 2 MiB
#define PS_PBS_AVCAP_BUSY 0x80a70008u
#define PS_PBS_RING_OVERRUN 0x80a70004u
// A mid-stream ReadVideo fault seen on long sessions: the console's Avcap/RemotePlay capture gives out (its daemon then
// respawns, exactly as on a client reconnect). Recoverable in place by reopening the capture, unlike a generic read error.
#define PS_PBS_READVIDEO_FAULT 0x80a70009u
// Cap on how many times one stream will reopen the capture in place before giving up and dropping the stream, so a capture
// that faults over and over can't thrash forever masking a genuinely dead pipeline.
#define PS_PBS_MAX_INPLACE_RECOVERIES 3u
// On a Moonlight reconnect the SceRemotePlay daemon PBS injects into is torn down and respawned; the whole open is retried
// (with a fresh pbs_ps4_capture_reset each time) until it succeeds or this many ms elapse, to ride out that respawn window.
// Kept short enough not to outlast the client's own stream-start timeout; a single failed attempt still leaves the process
// unquarantined, so the client's next reconnect also starts clean.
#define PS_PBS_OPEN_DEADLINE_MS 6000u

static FILE *session_log;
static void *handle;
static void *audio_handle;
static int began, initialized, started;
static uint64_t last_frame_ms;
static uint64_t packets;
// Warm capture: once opened, the SceRemotePlay daemon PBS injects into is held across Moonlight streams instead of torn
// down, because releasing it is what makes the daemon respawn (and a respawned-then-reused instance is the only one that
// re-opens cleanly). A reconnect then reuses the live capture — re-sending the cached SPS/PPS and asking for a keyframe —
// so there is no teardown/respawn race. warm is set once the daemon is streaming; capture_lost is set when a read fails
// mid-stream (the daemon died under us), which forces the next open to tear down and cold-open instead of reusing.
static int warm;
static int capture_lost;
static uint8_t warm_headers[256];
static size_t warm_headers_len;
// The clamped bitrate of the current stream, kept so an in-place recovery can reopen the capture with the same request.
static unsigned current_bitrate_kbps;
// How many times the capture has been reopened in place during this stream (reset on each fresh open).
static unsigned inplace_recoveries;

static uint64_t milliseconds(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static void note(const char *format, const char *what, int value) {
    if (!session_log) return;
    fprintf(session_log, format, what, value);
    fflush(session_log);
}

// A teardown/reconnect breadcrumb, flushed to the session log before the step it names runs, so if that step brings the
// host down the log's last line points at it. Used to localise an intermittent crash seen during rapid reconnect.
static void mark(const char *what) {
    if (!session_log) return;
    fprintf(session_log, ">> %s\n", what);
    fflush(session_log);
}

// Releases whatever an open set up (Stop, Close, Term, capture end), leaving the session log open so a retry can keep
// writing to it. Returns 0, or negative if a release step failed.
static int release_session(void) {
    int failed = 0;
    ps_pbs_audio_close();  // release the audio channel before the video session
    if (started) {
        mark("release: Stop");
        const int rc = pbs_ps4_stop(handle);
        note("%s -> %08x\n", "Stop", rc);
        if (rc < 0) failed = -1;
        started = 0;
    }
    if (handle) {
        mark("release: Close");
        const int rc = pbs_ps4_close(handle);
        note("%s -> %08x\n", "Close", rc);
        if (rc < 0) failed = -1;
        handle = NULL;
    }
    if (initialized) {
        mark("release: Term");
        const int rc = pbs_ps4_term();
        note("%s -> %08x\n", "Term", rc);
        if (rc < 0) failed = -1;
        initialized = 0;
    }
    if (began) {
        mark("release: capture_end");
        pbs_ps4_capture_end();
        began = 0;
    }
    mark("release: done");
    return failed;
}

// Ends a Moonlight stream. The capture daemon is kept warm (Init/Open/Start held) so the next stream reuses it without a
// teardown/respawn, unless the capture was lost mid-stream. Only the per-stream audio channel and the session log are
// closed here; ps_pbs_shutdown does the real daemon release on host exit.
int ps_pbs_close(void) {
    mark("close: begin");
    if (warm && started && handle && !capture_lost) {
        // Keep BOTH the video daemon and the audio channel warm: inject nothing into SceRemotePlay during a reconnect
        // teardown. The injected audio Stop/Close here was faulting the host (SIGBUS / general protection fault in the
        // ptrace call path) when a reconnect tore down while the client still held its session open (the Moonlight
        // Resume/Quit menu). Holding the audio channel open across reconnects removes that inject from the hot teardown
        // path entirely; the channel is only Stopped/Closed on the cold/lost path and on host shutdown.
        mark("close: holding daemon + audio warm");
        if (session_log) {
            fprintf(session_log, "stream end: packets=%llu, capture + audio held warm for reconnect\n",
                    (unsigned long long)packets);
            fclose(session_log);
            session_log = NULL;
        }
        return 0;
    }
    // Not warm, or the capture died under us: release the daemon fully (audio + video) so the next open cold-opens fresh.
    // This is the only close path that injects Stop/Close, and it does not run on an ordinary reconnect.
    mark("close: releasing daemon");
    const int failed = release_session();
    warm = 0;
    capture_lost = 0;
    if (session_log) {
        fprintf(session_log, "session end: packets=%llu released=%s\n", (unsigned long long)packets,
                failed ? "WITH ERRORS (next begin refused)" : "ok");
        fclose(session_log);
        session_log = NULL;
    }
    return failed;
}

// Full daemon release, called once on host shutdown (main_ps4.cpp) so the held warm capture is handed back to the system
// (native Remote Play can run again, and the next host load starts clean). Safe to call with nothing open.
void ps_pbs_shutdown(void) {
    if (!began && !started && !handle && !initialized && !audio_handle && !warm) return;
    release_session();  // Stop/Close/Term/capture end on the warm daemon (logs only if a session log is open)
    warm = 0;
    capture_lost = 0;
    if (session_log) {
        fprintf(session_log, "host shutdown: warm capture released\n");
        fclose(session_log);
        session_log = NULL;
    }
}

// One open attempt: begin -> Init -> request -> OpenVideoEx -> wait SPS/PPS -> Start. Returns the header length (>0) or a
// negative step code (logged): -3 begin refused, -4 Init, -5 request, -6 OpenVideoEx, -7 no SPS/PPS, -8 Start. Leaves
// began/initialized/handle/started set as far as it reached; the caller releases them with release_session().
static int open_sequence(unsigned bitrate_kbps, uint8_t *headers, size_t capacity) {
    FILE *pbs_log = session_log ? session_log : stderr;
    if (pbs_ps4_capture_begin(pbs_log)) {
        note("%s\n", "capture begin refused: unresolved previous ownership/teardown", 0);
        return -3;
    }
    began = 1;
    // Right after a previous host process let the capture go, its SceRemotePlay worker and gates can still be winding
    // down, and the first Init collides (seen once as Init -> error, which then poisoned that whole host load). PBS's
    // remote Init rolls its own control/attach back on failure, so a bounded retry is safe and mirrors PBS's own
    // transient-busy retry on OpenVideoEx. Give it up to ~2 s before giving up for good.
    int rc = -1;
    for (unsigned attempt = 1; attempt <= 5; ++attempt) {
        rc = pbs_ps4_init();
        note("%s -> %08x\n", attempt == 1 ? "Init" : "Init (retry)", rc);
        if (rc >= 0) break;
        if (attempt < 5) usleep(150000);
    }
    if (rc < 0) return -4;
    initialized = 1;
    uint32_t params[PBS_PS4_VIDEO_REQUEST_WORDS];
    if (pbs_ps4_make_video_request_at_bitrate(params, PS_PBS_HEIGHT, 0, 0, bitrate_kbps)) {
        note("%s\n", "video request rejected by PBS's ABI guard", 0);
        return -5;
    }
    // As native RemotePlay and PBS: retry only Avcap's "temporarily unavailable" with no handle returned, within ~2 s.
    // Any other failure, or a returned handle, is not retried: a blind reopen could create a second owner.
    const uint64_t open_began = milliseconds();
    unsigned busy = 0;
    for (;;) {
        rc = pbs_ps4_open(&handle, params);
        if ((uint32_t)rc != PS_PBS_AVCAP_BUSY || handle || milliseconds() - open_began >= 2016u) break;
        ++busy;
        usleep(16000);
    }
    if (busy) note("%s %d times\n", "OpenVideoEx busy, retried", (int)busy);
    note("%s -> %08x\n", "OpenVideoEx", rc);
    if (rc < 0 || !handle) {
        handle = NULL;  // a failed Open is quarantined, never closed or reopened blindly (PBS main.c)
        return -6;
    }
    // Before Start, wait for the encoder's headers as native RemotePlay does.
    unsigned char sps[128], pps[128];
    int sps_len = 0, pps_len = 0;
    const uint64_t until = milliseconds() + 2000;
    do {
        if (sps_len <= 0) sps_len = pbs_ps4_info(handle, 1, sps, sizeof sps);
        if (pps_len <= 0) pps_len = pbs_ps4_info(handle, 2, pps, sizeof pps);
        if (sps_len > 0 && pps_len > 0) break;
        usleep(5000);
    } while (milliseconds() < until);
    if (session_log) fprintf(session_log, "Pre-Start GetInfo SPS=%d PPS=%d\n", sps_len, pps_len);
    const size_t needed = 8 + (size_t)(sps_len > 0 ? sps_len : 0) + (size_t)(pps_len > 0 ? pps_len : 0);
    if (sps_len <= 0 || sps_len > 128 || pps_len <= 0 || pps_len > 128 || (sps[0] & 31) != 7 || (pps[0] & 31) != 8 ||
        needed > capacity)
        return -7;
    static const uint8_t start_code[4] = {0, 0, 0, 1};
    memcpy(headers, start_code, 4);
    memcpy(headers + 4, sps, (size_t)sps_len);
    memcpy(headers + 4 + sps_len, start_code, 4);
    memcpy(headers + 8 + sps_len, pps, (size_t)pps_len);
    rc = pbs_ps4_start(handle);
    note("%s -> %08x\n", "Start", rc);
    if (rc < 0) return -8;
    started = 1;
    last_frame_ms = milliseconds();
    return (int)needed;
}

int ps_pbs_open(const char *log_path, unsigned bitrate_kbps, uint8_t *headers, size_t capacity) {
    if (session_log) return -1;  // a stream is already being set up (streams are serialised by the caller)
    // Sessions append, so a failure isn't lost to the client's retries that follow it; past 1 MB the file starts anew.
    struct stat st;
    session_log = fopen(log_path, stat(log_path, &st) == 0 && st.st_size > 1024 * 1024 ? "w" : "a");
    packets = 0;
    const uint32_t firmware_version = kernel_get_fw_version();
    if (bitrate_kbps < 1000) bitrate_kbps = 1000;
    if (bitrate_kbps > 15000) bitrate_kbps = 15000;
    current_bitrate_kbps = bitrate_kbps;
    inplace_recoveries = 0;
    if (session_log) {
        char when[32] = "";
        const time_t now = time(NULL);
        struct tm local;
        if (localtime_r(&now, &local)) strftime(when, sizeof when, "%Y-%m-%d %H:%M:%S", &local);
        fprintf(session_log, "\n=== %s ProsperoSunshine PBS session pid=%d fw=%08x %dp60 bitrate=%u kbps\n", when, (int)getpid(),
                firmware_version, PS_PBS_HEIGHT, bitrate_kbps);
        fflush(session_log);
    }
    // Warm reuse: a daemon from an earlier stream in this process is still held. Reconnect to it instead of reopening (which
    // would tear it down and gamble on a clean respawn). A keyframe request doubles as a liveness probe — if the worker no
    // longer answers, the daemon died while warm, so fall through to a cold open. Otherwise hand back the cached SPS/PPS and
    // ask for an IDR so the (re)connecting client has an entry point.
    if (warm && started && handle && !capture_lost && warm_headers_len > 0) {
        mark("open: warm reuse, keyframe probe");
        if (warm_headers_len <= capacity && ps_pbs_keyframe() >= 0) {
            mark("open: warm reuse ok");
            memcpy(headers, warm_headers, warm_headers_len);
            if (session_log) {
                fprintf(session_log, "reusing warm capture (daemon held); %zu header bytes, keyframe requested\n",
                        warm_headers_len);
                fflush(session_log);
            }
            last_frame_ms = milliseconds();
            return (int)warm_headers_len;
        }
        note("%s\n", "warm capture no longer responding; releasing and cold-opening", 0);
    }
    // Cold open. Drop any stale daemon state (a dead warm capture, or a half-open from a previous failure) first.
    if (began || started || handle || initialized) release_session();
    warm = 0;
    capture_lost = 0;
    // PBS finds its kernel layout at run time; without one it makes no kernel patches and no capture.
    if (!pbs_ps4_firmware_find(firmware_version)) {
        note("%s (fw=%08x)\n", "PS4 kernel layout unavailable or unsupported", (int)firmware_version);
        ps_pbs_close();
        return -2;
    }
    // Reconnect recovery for the cold path: SceRemotePlay may have been torn down and respawned since this process last
    // held it, leaving PBS quarantined with a control context pointing at a dead pid. pbs_ps4_capture_reset clears that
    // sticky state so the attempt attaches to the current daemon as a freshly loaded host would (a no-op on a clean first
    // open); the whole open is retried across the respawn window. Warm reuse above means this cold path now runs only for
    // the first stream of a process or after a lost capture, not on an ordinary reconnect.
    const uint64_t open_deadline = milliseconds() + PS_PBS_OPEN_DEADLINE_MS;
    int rc;
    for (unsigned attempt = 1;; ++attempt) {
        pbs_ps4_capture_reset(session_log);
        rc = open_sequence(bitrate_kbps, headers, capacity);
        if (rc > 0) {
            // Cache the parameter sets and hold this daemon warm for the next stream.
            if ((size_t)rc <= sizeof warm_headers) {
                memcpy(warm_headers, headers, (size_t)rc);
                warm_headers_len = (size_t)rc;
                warm = 1;
            }
            return rc;
        }
        release_session();  // tear down this attempt; keep the session log open for the retry
        if (milliseconds() >= open_deadline) break;
        if (session_log) {
            fprintf(session_log, "open attempt %u failed (step %d); resetting and retrying\n", attempt, rc);
            fflush(session_log);
        }
        usleep(500000);  // let SceRemotePlay finish respawning before the next attempt
    }
    ps_pbs_close();
    return rc;
}

// In-place recovery from a mid-stream ReadVideo fault (0x80A70009). The console's Avcap/RemotePlay capture has given out and
// its daemon is respawning under us — the same situation a client reconnect recovers from. Instead of dropping the Moonlight
// stream and making the client reconnect, tear the faulted capture down and cold-reopen it in place (the same
// pbs_ps4_capture_reset + open_sequence the reconnect cold path runs), reopen the per-stream audio channel if it was open,
// and let the fresh Start emit a new IDR. The client keeps its session and sees a brief stall, then a new keyframe. Returns 0
// on success (the caller treats it as "no frame yet" and keeps streaming) or -1 to fall back to today's behaviour: mark the
// capture lost and end the stream, which the client's own reconnect then recovers. The client is still decoding against the
// SPS/PPS from the original open, so recovery is abandoned (-1) if the encoder comes back with different parameter sets.
static int recover_capture_in_place(void) {
    if (warm_headers_len == 0 || warm_headers_len > sizeof warm_headers) return -1;  // no cached headers to validate against
    if (inplace_recoveries >= PS_PBS_MAX_INPLACE_RECOVERIES) {
        note("%s\n", "in-place recovery budget exhausted; ending the stream", 0);
        return -1;
    }
    ++inplace_recoveries;
    const int had_audio = audio_handle != NULL;
    mark("recover: ReadVideo fault 0x80a70009, reopening the capture in place");
    release_session();  // drop the faulted video + audio; the daemon is respawning under us
    warm = 0;
    uint8_t scratch[256];
    const uint64_t deadline = milliseconds() + PS_PBS_OPEN_DEADLINE_MS;
    int rc = -1;
    for (unsigned attempt = 1;; ++attempt) {
        pbs_ps4_capture_reset(session_log);
        rc = open_sequence(current_bitrate_kbps, scratch, sizeof scratch);
        if (rc > 0) break;
        release_session();  // tear down this attempt; keep the session log open for the retry
        if (milliseconds() >= deadline) break;
        if (session_log) {
            fprintf(session_log, "in-place recovery attempt %u failed (step %d); resetting and retrying\n", attempt, rc);
            fflush(session_log);
        }
        usleep(500000);  // let SceRemotePlay finish respawning before the next attempt
    }
    if (rc <= 0) {
        note("%s\n", "in-place recovery could not reopen the capture; ending the stream", 0);
        return -1;  // leave capture_lost to the caller
    }
    if ((size_t)rc != warm_headers_len || memcmp(scratch, warm_headers, warm_headers_len) != 0) {
        note("%s\n", "in-place recovery: SPS/PPS changed on reopen; ending the stream so the client re-signals", 0);
        release_session();
        return -1;
    }
    warm = 1;
    if (had_audio) ps_pbs_audio_open();  // restore the per-stream audio channel the release closed (video already recovered)
    last_frame_ms = milliseconds();
    if (session_log) {
        fprintf(session_log, "in-place recovery ok (attempt %u/%u); capture reopened, fresh IDR to follow\n",
                inplace_recoveries, (unsigned)PS_PBS_MAX_INPLACE_RECOVERIES);
        fflush(session_log);
    }
    return 0;
}

int ps_pbs_read(void *destination, size_t capacity) {
    if (!started) return -1;
    unsigned char info[0x40] = {0};
    // flags=1: the nonblocking ring read PBS uses; the native wait can't be cancelled.
    const int rc = pbs_ps4_read(handle, destination, capacity < PS_PBS_READ_LIMIT ? capacity : PS_PBS_READ_LIMIT, info, 1);
    if ((uint32_t)rc == PS_PBS_RING_OVERRUN) {
        // The reader resynchronized; the frames after it need a new IDR.
        note("%s at packet %d, requesting IDR\n", "Avcap ring overrun", (int)packets);
        if (pbs_ps4_keyframe(handle) < 0) {
            capture_lost = 1;  // the worker no longer answers: the warm daemon died, cold-open next time
            return -1;
        }
        return 0;
    }
    if (rc < 0) {
        note("%s rc=%08x\n", "ReadVideo failed", rc);
        // A 0x80A70009 fault is the recoverable kind (the capture daemon is respawning): reopen in place and keep the stream
        // alive. Any other read error, or a failed recovery, is treated as a lost capture as before.
        if ((uint32_t)rc == PS_PBS_READVIDEO_FAULT && recover_capture_in_place() == 0)
            return 0;
        capture_lost = 1;  // the capture is gone; ps_pbs_close releases the daemon instead of holding it warm
        return -1;
    }
    if (rc > 0) {
        if (session_log && (packets == 0 || packets == 59)) {
            fprintf(session_log, "packet[%llu] len=%d prefix=", (unsigned long long)packets, rc);
            for (int i = 0; i < 16 && i < rc; ++i) fprintf(session_log, "%02x", ((const uint8_t *)destination)[i]);
            fputc('\n', session_log);
            fflush(session_log);
        }
        ++packets;
        last_frame_ms = milliseconds();
        return rc;
    }
    if (milliseconds() - last_frame_ms > 3000) {
        note("%s after %d packets\n", "ReadVideo stalled for 3 s", (int)packets);
        capture_lost = 1;  // the pipeline stopped delivering; release the daemon rather than hold a dead one warm
        return -1;
    }
    return 0;
}

int ps_pbs_keyframe(void) {
    if (!started) return -1;
    const int rc = pbs_ps4_keyframe(handle);
    if (rc < 0) note("%s -> %08x\n", "Keyframe", rc);
    return rc < 0 ? -1 : 0;
}

int ps_pbs_audio_open(void) {
    if (!started) return -1;
    if (audio_handle) {
        // Audio is held warm across reconnects (see ps_pbs_close): the channel from the previous stream is still open on
        // the held daemon, so reuse it without re-injecting OpenAudioEx/Start. The caller's audio bridge is still per-stream.
        note("%s\n", "audio reuse (held warm on daemon)", 0);
        return 0;
    }
    // 16-byte OpenAudioEx config, taken verbatim from a live Remote Play session (ps4debug on SceRemotePlay pid 47: found
    // remoteplay's call site OpenAudioEx(&handle, &obj+0x204) and read the exact bytes it passes — three live buffers all
    // agreed). RemotePlay uses OpenAudioEx, NOT the plain OpenAudio, and this is the config the AV service accepts:
    //   [0x00]=0  [0x04]=0  [0x08]=1  [0x0C]=0x1f400 (128000)
    // +0x04 is 0 here, so the libSceAvcap config[+4]==2 branch (which needs extra caller setup we don't have — the source
    // of our earlier 0x80a90005) is skipped; this is the normal full game-audio session. pbs_ps4_audio_open resolves
    // sceVshAvcapOpenAudioEx and Starts the returned handle, as RemotePlay does.
    static const uint8_t config[16] = {
        0x00, 0x00, 0x00, 0x00,  // [0x00] = 0
        0x00, 0x00, 0x00, 0x00,  // [0x04] = 0
        0x01, 0x00, 0x00, 0x00,  // [0x08] = 1
        0x00, 0xf4, 0x01, 0x00,  // [0x0C] = 128000 (0x1f400)
    };
    const int rc = pbs_ps4_audio_open(&audio_handle, config, sizeof config);
    note("%s -> %08x\n", "audio open", rc);  // PBS logs the handle and the OpenAudioEx/Start return codes
    return rc < 0 ? rc : 0;
}

int ps_pbs_audio_read(void *destination, size_t capacity) {
    if (!audio_handle) return -1;
    unsigned char info[0x40] = {0};
    return pbs_ps4_audio_read(audio_handle, destination, capacity, info);
}

void ps_pbs_audio_close(void) {
    if (!audio_handle) return;
    mark("audio_close: Stop/Close");
    pbs_ps4_audio_close(audio_handle);
    mark("audio_close: done");
    audio_handle = NULL;
}
