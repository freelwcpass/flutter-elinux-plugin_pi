// Copyright 2021 Sony Group Corporation. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "gst_video_player.h"

#include <fcntl.h>
#include <glob.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <iostream>
#include <streambuf>
#include <string>
#include <vector>

namespace {
// Numeric GObject properties differ in type between elements and GStreamer
// versions (connection-speed is guint on hlsdemux but guint64 on playbin,
// bandwidth-target-ratio is a float) — go through GValue so the type always
// matches. Both return false when the element lacks the property.
bool SetNumericProperty(GstElement* element, const char* name, double value) {
  GParamSpec* pspec =
      g_object_class_find_property(G_OBJECT_GET_CLASS(element), name);
  if (!pspec) return false;
  GValue v = G_VALUE_INIT;
  g_value_init(&v, pspec->value_type);
  switch (G_TYPE_FUNDAMENTAL(pspec->value_type)) {
    case G_TYPE_UINT:
      g_value_set_uint(&v, static_cast<guint>(value));
      break;
    case G_TYPE_UINT64:
      g_value_set_uint64(&v, static_cast<guint64>(value));
      break;
    case G_TYPE_INT:
      g_value_set_int(&v, static_cast<gint>(value));
      break;
    case G_TYPE_INT64:
      g_value_set_int64(&v, static_cast<gint64>(value));
      break;
    case G_TYPE_FLOAT:
      g_value_set_float(&v, static_cast<gfloat>(value));
      break;
    case G_TYPE_DOUBLE:
      g_value_set_double(&v, value);
      break;
    default:
      g_value_unset(&v);
      return false;
  }
  g_object_set_property(G_OBJECT(element), name, &v);
  g_value_unset(&v);
  return true;
}

bool GetNumericProperty(GstElement* element, const char* name, double* out) {
  GParamSpec* pspec =
      g_object_class_find_property(G_OBJECT_GET_CLASS(element), name);
  if (!pspec || !(pspec->flags & G_PARAM_READABLE)) return false;
  GValue v = G_VALUE_INIT;
  g_value_init(&v, pspec->value_type);
  g_object_get_property(G_OBJECT(element), name, &v);
  bool ok = true;
  switch (G_TYPE_FUNDAMENTAL(pspec->value_type)) {
    case G_TYPE_UINT:
      *out = g_value_get_uint(&v);
      break;
    case G_TYPE_UINT64:
      *out = static_cast<double>(g_value_get_uint64(&v));
      break;
    case G_TYPE_INT:
      *out = g_value_get_int(&v);
      break;
    case G_TYPE_INT64:
      *out = static_cast<double>(g_value_get_int64(&v));
      break;
    case G_TYPE_FLOAT:
      *out = g_value_get_float(&v);
      break;
    case G_TYPE_DOUBLE:
      *out = g_value_get_double(&v);
      break;
    default:
      ok = false;
  }
  g_value_unset(&v);
  return ok;
}

// hlsdemux2 takes the rate in bits/sec as connection-bitrate and keeps
// connection-speed (kbps) only as a deprecated alias; legacy hlsdemux has just
// connection-speed. Either way the demuxer uses this figure instead of its
// own measurement when picking a rendition.
void SetConnectionSpeedKbps(GstElement* element, guint64 kbps) {
  if (SetNumericProperty(element, "connection-bitrate",
                         static_cast<double>(kbps) * 1000.0)) {
    return;
  }
  SetNumericProperty(element, "connection-speed", static_cast<double>(kbps));
}

// Pipeline teardown deadlocks seen on devices (2026-11-26, gdb backtraces from
// two frozen boxes):
//  - set_state(NULL) never returned: hlsdemux2's change_state waited on its
//    scheduler thread, which waited on its download thread, which waited on a
//    mutex. The platform thread was joining that thread, so the app froze.
//  - set_state(NULL) returned without the pipeline reaching NULL; the final
//    unref then deactivated pads still owned by running streaming threads
//    and blocked forever on a pad stream lock.
// The second case was seen again on 2026-12-04 (TCL, on 5 GHz Wi-Fi): the
// demuxer's output task held a stream lock while blocked pushing into a full
// queue, and the audio sink was blocked waiting for preroll. DestroyPipeline()
// therefore never unrefs a pipeline that is not in NULL. It first unblocks
// those threads with FLUSH_START and retries (RecoverPipelineToNull below), so
// the app keeps running. Only if that also fails, or the teardown hangs for
// kTeardownStallSecs, is the process aborted for the launcher to restart:
// keeping a half-dead pipeline is unsafe, because its streaming threads still
// call our probes and callbacks.
constexpr int kTeardownStallSecs = 20;

// How long each NULL attempt waits for the state change to finish. Bounded so
// that every recovery step gets its turn well within kTeardownStallSecs.
constexpr GstClockTime kNullWaitTimeout = 3 * GST_SECOND;

class TeardownStallGuard {
 public:
  TeardownStallGuard() : state_(std::make_shared<State>()) {
    std::shared_ptr<State> state = state_;
    std::thread([state]() {
      std::unique_lock<std::mutex> lock(state->mutex);
      if (!state->cv.wait_for(lock, std::chrono::seconds(kTeardownStallSecs),
                              [&state] { return state->done; })) {
        std::cerr << "TEARDOWN-STUCK: pipeline teardown did not finish in "
                  << kTeardownStallSecs
                  << "s; aborting so the launcher restarts SOATV" << std::endl;
        std::abort();
      }
    }).detach();
  }
  ~TeardownStallGuard() {
    {
      std::lock_guard<std::mutex> lock(state_->mutex);
      state_->done = true;
    }
    state_->cv.notify_all();
  }
  TeardownStallGuard(const TeardownStallGuard&) = delete;
  TeardownStallGuard& operator=(const TeardownStallGuard&) = delete;

 private:
  struct State {
    std::mutex mutex;
    std::condition_variable cv;
    bool done = false;
  };
  std::shared_ptr<State> state_;
};

// Takes the pipeline to NULL and waits for it. Returns true once it is NULL.
bool SetPipelineNull(GstElement* pipeline, const char* attempt) {
  const GstStateChangeReturn set_ret =
      gst_element_set_state(pipeline, GST_STATE_NULL);
  GstState current = GST_STATE_VOID_PENDING;
  const GstStateChangeReturn get_ret =
      gst_element_get_state(pipeline, &current, NULL, kNullWaitTimeout);
  if (set_ret != GST_STATE_CHANGE_FAILURE &&
      get_ret != GST_STATE_CHANGE_FAILURE && current == GST_STATE_NULL) {
    return true;
  }
  std::cerr << "TEARDOWN: " << attempt << " NULL transition incomplete (set="
            << gst_element_state_change_return_get_name(set_ret)
            << ", get=" << gst_element_state_change_return_get_name(get_ret)
            << ", state=" << gst_element_state_get_name(current) << ")"
            << std::endl;
  return false;
}

// Returns a ref to every object the iterator yields, then frees it. Callers
// act on the objects afterwards, without the bin lock the iterator holds
// while stepping (gst_iterator_foreach would call back under that lock).
std::vector<GstObject*> CollectObjects(GstIterator* it) {
  std::vector<GstObject*> objects;
  GValue item = G_VALUE_INIT;
  bool done = false;
  while (!done) {
    switch (gst_iterator_next(it, &item)) {
      case GST_ITERATOR_OK:
        objects.push_back(GST_OBJECT(g_value_dup_object(&item)));
        g_value_reset(&item);
        break;
      case GST_ITERATOR_RESYNC:
        for (GstObject* object : objects) gst_object_unref(object);
        objects.clear();
        gst_iterator_resync(it);
        break;
      default:  // DONE or ERROR
        done = true;
        break;
    }
  }
  if (G_IS_VALUE(&item)) g_value_unset(&item);
  gst_iterator_free(it);
  return objects;
}

// Sends FLUSH_START into every sink pad in the pipeline. This wakes streaming
// threads that a NULL transition cannot reach while they are blocked: a sink
// waiting for preroll, a queue or multiqueue push waiting for space. Their
// tasks then return FLUSHING and release their pad stream locks. FLUSH_START
// is not serialized, so sending it does not need those locks. No FLUSH_STOP
// follows: the pipeline is only going to NULL. Returns the pads flushed.
int FlushAllSinkPads(GstElement* pipeline) {
  int flushed = 0;
  for (GstObject* element :
       CollectObjects(gst_bin_iterate_recurse(GST_BIN(pipeline)))) {
    for (GstObject* pad :
         CollectObjects(gst_element_iterate_sink_pads(GST_ELEMENT(element)))) {
      gst_pad_send_event(GST_PAD(pad), gst_event_new_flush_start());
      gst_object_unref(pad);
      ++flushed;
    }
    gst_object_unref(element);
  }
  return flushed;
}

// Sets every element in the pipeline, including those inside nested bins, to
// NULL on its own, so one element that fails its state change no longer stops
// the bin from shutting down the others.
void SetEveryElementNull(GstElement* pipeline) {
  for (GstObject* element :
       CollectObjects(gst_bin_iterate_recurse(GST_BIN(pipeline)))) {
    gst_element_set_state(GST_ELEMENT(element), GST_STATE_NULL);
    gst_object_unref(element);
  }
}

// Brings a pipeline whose NULL transition did not complete to NULL without
// restarting the app. Returns true once the pipeline is NULL.
bool RecoverPipelineToNull(GstElement* pipeline) {
  const int flushed = FlushAllSinkPads(pipeline);
  std::cerr << "TEARDOWN: sent FLUSH_START to " << flushed
            << " sink pads to unblock streaming threads" << std::endl;
  if (SetPipelineNull(pipeline, "after flush")) {
    std::cerr << "TEARDOWN-RECOVERED: pipeline reached NULL after flush"
              << std::endl;
    return true;
  }

  SetEveryElementNull(pipeline);
  if (SetPipelineNull(pipeline, "after per-element NULL")) {
    std::cerr << "TEARDOWN-RECOVERED: pipeline reached NULL after setting "
                 "each element to NULL"
              << std::endl;
    return true;
  }
  return false;
}
}  // namespace

namespace {
class TimestampedStreambuf final : public std::streambuf {
 public:
  explicit TimestampedStreambuf(std::streambuf* destination)
      : destination_(destination) {}

 protected:
  int_type overflow(int_type ch) override {
    std::lock_guard<std::mutex> lock(mutex_);
    if (ch == traits_type::eof()) return traits_type::not_eof(ch);
    WriteChar(static_cast<char>(ch));
    return ch;
  }

  std::streamsize xsputn(const char* text, std::streamsize count) override {
    std::lock_guard<std::mutex> lock(mutex_);
    for (std::streamsize i = 0; i < count; ++i) WriteChar(text[i]);
    return count;
  }

  int sync() override {
    std::lock_guard<std::mutex> lock(mutex_);
    return destination_->pubsync();
  }

 private:
  void WriteChar(char ch) {
    if (at_line_start_) WriteTimestamp();
    destination_->sputc(ch);
    at_line_start_ = ch == '\n';
  }

  void WriteTimestamp() {
    const auto now = std::chrono::system_clock::now();
    const auto millis = std::chrono::duration_cast<std::chrono::milliseconds>(
                            now.time_since_epoch()) %
                        1000;
    const std::time_t now_time = std::chrono::system_clock::to_time_t(now);
    std::tm local_time{};
    localtime_r(&now_time, &local_time);

    char timestamp[64];
    std::strftime(timestamp, sizeof(timestamp), "%Y-%m-%d %H:%M:%S",
                  &local_time);
    char prefix[96];
    std::snprintf(prefix, sizeof(prefix), "[%s.%03lld] ", timestamp,
                  static_cast<long long>(millis.count()));
    destination_->sputn(prefix, std::char_traits<char>::length(prefix));
    at_line_start_ = false;
  }

  std::streambuf* destination_;
  std::mutex mutex_;
  bool at_line_start_ = true;
};

TimestampedStreambuf* g_timestamped_stdout = nullptr;
TimestampedStreambuf* g_timestamped_stderr = nullptr;
std::streambuf* g_original_stdout = nullptr;
std::streambuf* g_original_stderr = nullptr;

void InstallTimestampedLogging() {
  if (g_timestamped_stdout) return;
  g_original_stdout = std::cout.rdbuf();
  g_original_stderr = std::cerr.rdbuf();
  g_timestamped_stdout = new TimestampedStreambuf(g_original_stdout);
  g_timestamped_stderr = new TimestampedStreambuf(g_original_stderr);
  std::cout.rdbuf(g_timestamped_stdout);
  std::cerr.rdbuf(g_timestamped_stderr);
}

void UninstallTimestampedLogging() {
  if (!g_timestamped_stdout) return;
  std::cout.rdbuf(g_original_stdout);
  std::cerr.rdbuf(g_original_stderr);
  delete g_timestamped_stdout;
  delete g_timestamped_stderr;
  g_timestamped_stdout = nullptr;
  g_timestamped_stderr = nullptr;
  g_original_stdout = nullptr;
  g_original_stderr = nullptr;
}

// GstAutoplugSelectResult is defined by gst-plugins-base but is not exported
// in a public header on all target images. These are its stable signal values.
constexpr gint kAutoplugSelectTry = 0;
constexpr gint kAutoplugSelectSkip = 2;

// Maximum buffer target for live playback. VOD starts with a 4-second target
// and expands it as real buffered occupancy reaches 4, 14, and 30 seconds.
constexpr double kBufferTargetSecs = 60.0;
constexpr double kVodInitialBufferTargetSecs = 4.0;
constexpr double kVodBufferTargetsSecs[] = {14.0, 30.0, 60.0};
constexpr double kVodAbrReadyBufferSecs = 14.0;

// --- Anti-flap ABR tuning ---
// The "healthy buffer" line, in seconds. A buffer at/above this PROVES the
// current rung is sustainable, so (a) a low bandwidth estimate (this link's
// estimate is very noisy — cv routinely >100%) must NOT drop the rung above it
// (the buffer absorbs the variance — otherwise pure quality pumping), and
// (b) up-switching is only allowed at/above it. Scaled 15 -> 30 s alongside
// the kBufferTargetSecs doubling (task #60) so this stays at 50% of target —
// the "comfortable" zone. Still well below the true live-edge plateau (the
// multiqueue can hold roughly 60 s of content on cache-target=60s).
constexpr double kHealthyBufferSecs = 30.0;
// Even below the floor, require a >=20% drop to persist across this many 1 s
// AbrTick cycles before acting, so a single dipped sample can't flap the rung.
constexpr int kSustainedDropTicks = 3;

// Number of consecutive AbrTick cycles the predicted throughput has to sit
// below the currently-published rate before we down-switch even though the
// buffer is still healthy. Distinguishes a genuine sustained decline (network
// has actually changed for the worse) from noisy dips (predicted swings
// around published, buffer absorbs it). Device log 2026-07-31 18:22-18:23:
// predicted 446/517/257/307 kbps for four ticks while published stayed at
// 1091 kbps. The buffer eventually drained anyway; a proactive down-switch
// on the first few ticks of undershoot would have preserved playback.
// Longer than kSustainedDropTicks (3) so noisy dips at a healthy buffer
// don't flap the rung, but short enough to catch a real decline early.
constexpr int kSustainedUndershootTicks = 5;

// Mirror of the undershoot detector for the trapped-low-rate case: after a
// buffer emergency drops the published rate to something like 177 kbps, the
// buffer can't reach the "healthy" line because the low rate starves the
// pipeline. So the normal up-switch gate never opens even though the network
// has fully recovered. Device log 2026-08-03 14:14 held 177 kbps for 6+
// minutes while predicted showed 6-18 Mbps. Escape trigger: predicted has
// been >=kTrappedRateMultiplier x published for kTrappedRateTicks consecutive
// ticks. When it fires, publish an up-switch regardless of buffer state.
constexpr int kTrappedRateTicks = 5;
constexpr double kTrappedRateMultiplier = 5.0;

// Minimum time between a (non-emergency) down-switch and a subsequent
// up-switch. The 11:20:29 -> 11:20:30 log showed a bandwidth-drop and an
// up-switch fire one second apart on a jittery link; the two decisions
// disagreed on direction but the estimate hadn't actually stabilised, and
// hlsdemux ended up re-selecting essentially the same rung. Holding the new
// (lower) rung for a stability window lets the estimate settle before we
// let it climb again.
constexpr int kPostDownDwellSecs = 20;

// --- ABR calm-mode tunables (task #46, 2026-08-17) ---
//
// Post-ABR-decision cooldown: after ANY ABR decision (first-estimate,
// up-switch, down-switch, emergency, undershoot, trapped-rate escape),
// no new ABR decision fires for this many seconds. Prevents the feedback
// loop where a rebuild's cold-start throughput samples fire a new decision
// on stale/jumpy data. BBC News 2026-08-17 log showed 30 restarts in 37 min
// (one every 74s) driving a 19x buffer-collapse rate vs single-variant
// baseline; median gap between BBC collapses was 84s — almost the exact
// ABR cadence. 60s is a segment × ~5, long enough for throughput sampling
// to stabilise, short enough that a genuine sustained decline still gets
// acted on within a segment.
constexpr int kPostAbrDecisionCooldownSecs = 60;

// Up-switch dwell: minimum interval between successive up-switches. Was
// 30s. Bumped to 90s so a brief upward network spike doesn't jump rung
// and immediately regret it on the next dip. 90s ≈ 9 typical HLS segments,
// long enough that the current rung has proven stable before climbing.
constexpr int kUpSwitchDwellSecs = 90;

// Fragile-pipeline window: an up-switch that fires within this many seconds
// of first-publish gets routed through ABR_RESTART instead of in-place
// SetConnectionSpeedKbps. The BBC News 2026-08-17 10:47 crash happened on
// an in-place up-switch to a pipeline barely 55s old that had just
// completed an in-place rendition renegotiation from 360p to 720p 4s
// earlier. libstdc++/libc heap primitive was called with a corrupted
// size argument (0xffffffffffffdea2) — consistent with a UAF or double-
// free in the GStreamer inputselector re-plug path. Redirecting fragile
// up-switches through the same clean-rebuild path Scope 1 uses for
// down-switches removes the race.
constexpr int kFragilePipelineSecs = 60;

// Post-BUFFER-COLLAPSE quiet window: an up-switch fired within this many
// seconds of the last BUFFER-COLLAPSE is considered "during recovery" and
// gets routed through ABR_RESTART. Same rationale as fragile-pipeline: a
// pipeline that just recovered from a collapse is in a re-plugging state
// where in-place variant switches are unsafe.
constexpr int kPostCollapseQuietSecs = 30;

// Up-switch stability requirement: coefficient of variation ceiling.
// Above this value, network is too jittery to be publishing rendition
// changes safely — an up-switch to a higher rung on top of unstable
// throughput samples typically triggers a buffer emergency within
// seconds. BBC News 2026-08-17 10:47:05 up-switch was decided at cv=87%,
// crashed immediately. cv=60% is a reasonable ceiling: above it, defer
// the up-switch. Down-switches under high cv are still allowed because
// they're moving toward safety, not away from it.
constexpr double kUpSwitchMaxCv = 0.60;

// Cold-start rung hint (kbps) fed to hlsdemux as "connection-speed". Sized
// so hlsdemux picks 360p on this project's manifest (960 kbps rendition):
// 1500 leaves headroom above 360p's 960 but stays below 480p's 1800. A
// conservative first pick lets ABR climb toward the rung the link actually
// sustains, instead of forcing top-rung and rebuffering on any link that
// can't feed a 720p first segment inside the preroll window (device log
// 2026-07-31 09:37:08-38 showed exactly this: healthy ~4 Mbps average
// throughput, buffer plateau at 5s during 720p first-segment fetch, false
// NETWORK_TOO_SLOW fire).
//
// KNOWN REGRESSION until Scope 1 lands: an up-switch after a low-rung
// cold-start can trip the bcm2835-codec pool geometry bug (S_FMT "Device
// has no supported format" verified on device 2026-07-30 when growing then
// shrinking the pool). On that path the pipeline errors out and Dart's
// existing reconnect flow rebuilds fresh at the last hint. Bounded churn is
// preferable to never-starting; the root fix is on a separate branch.
constexpr guint64 kColdStartConnSpeedKbps = 1500;

// ABR switching kill-switch (2026-11-06). With switching off (the default) the
// stream is pinned to one 720p rendition for its whole life: the demuxer gets
// a fixed connection rate once at startup and the ABR engine never changes it
// and never emits ABR_RESTART. The engine still measures and logs what it
// WOULD have done ("ABR[observe-only]"), so its decisions can be studied
// against real playback without acting on them. SOATV_ABR=on turns switching
// back on for the whole process.
//
// The pin works by rate because neither demuxer selects renditions by
// resolution: both pick the highest variant whose BANDWIDTH fits the
// connection rate and fall back to the lowest variant when none fits. 6000
// kbps covers this project's 720p renditions (device logs 2026-11-04 decoded
// 1280x720 at every rate from 1500 to 6300 kbps) while staying under a typical
// 1080p rung. hlsdemux2 additionally gets max-video-width/height when its
// build has them, which makes the 720p ceiling exact.
constexpr bool kAbrSwitchingDefault = false;
constexpr guint64 kPinnedConnSpeedKbps = 6000;
constexpr int kPinnedMaxVideoWidth = 1280;
constexpr int kPinnedMaxVideoHeight = 720;

// Startup readiness is based on a decoded video frame, not a buffering
// percentage. A live playbin queue can reach 100% while the decoder or video
// sink is still unable to deliver a frame, so keep startup bounded by a real
// frame-arrival deadline instead of waiting on queue state.
constexpr int kFirstFrameStartupTimeoutSecs = 10;

// Live underrun hold (see underrun_hold_active_ in the header). Resume once
// hlsdemux2 has refilled to this share of its 60 s high watermark (~6 s), or
// once this many new media segments have downloaded since the pause, whichever
// comes first. If the stream has not refilled within the wait limit, fall back
// to the existing frozen-playback rebuild. Device log 2026-12-08 13:30:40
// showed a 14 s origin gap; 20 s covers that while bounding the worst case.
constexpr int kUnderrunResumePercent = 10;
constexpr uint64_t kUnderrunResumeSegments = 2;
constexpr int kUnderrunMaxHoldSecs = 20;

// Back-to-back holds escalate: a hold starting within kUnderrunRepeatWindowSecs
// of the previous one raises the level, which adds a minimum hold time before
// the resume conditions count (and allows a longer wait). Device log
// 2026-12-16 20:33-20:36 showed 48 holds in 3.5 min on a link delivering a
// quarter of the lowest rung's bitrate: hlsdemux2 reported 10-18% at resume
// yet ran dry again within 0.2-1 s, so its percent alone cannot gate a resume
// there. Longer, rarer waits beat a slideshow. kUnderrunRelaxSecs of playback
// without a hold drops back to level 0.
constexpr int kUnderrunRepeatWindowSecs = 20;
constexpr int kUnderrunRelaxSecs = 60;
constexpr int kUnderrunMaxLevel = 3;
constexpr int kUnderrunMinHoldMsByLevel[kUnderrunMaxLevel + 1] = {0, 4000, 8000,
                                                                  15000};
constexpr int kUnderrunMaxHoldSecsByLevel[kUnderrunMaxLevel + 1] = {
    kUnderrunMaxHoldSecs, 30, 40, 45};

// Poll interval for the preroll wait. Fast enough to feel responsive on a good
// link; slow enough not to spam gst_query_new_buffering().
constexpr int kPrerollPollMs = 500;

// Stable machine prefix on the error string handed to Flutter for a stream that
// is unavailable due to entitlement (subscription lapsed / channel
// de-entitled), as opposed to a transient/network error. The Dart side branches
// on this: it must surface a "check your subscription" flow and NOT enter the
// reconnect loop (reconnect just thrashes re-auth against a stream it can no
// longer play).
constexpr char kStreamUnavailablePrefix[] = "STREAM_UNAVAILABLE: ";

// Stable machine prefix on the error string handed to Flutter when the preroll
// gate makes no meaningful progress for a long window — i.e. the network is
// sustained below the lowest-rung's segment rate and the 15 s cold-start line
// is genuinely unreachable. The Dart side branches on this to render a "check
// your connection" UI instead of leaving the spinner up indefinitely; it does
// NOT count against the reconnect budget the way a transient error does,
// because retrying against the same slow link will keep failing the same way.
constexpr char kNetworkTooSlowPrefix[] = "NETWORK_TOO_SLOW: ";

// ENOTSUPP (524, "Unknown error 524" in alsa-lib's message): the vc4 HDMI
// audio driver refuses to open because it believes the sink has no audio.
bool IsAlsaDeviceUnsupported(const GError* error, const gchar* debug) {
  std::string text;
  if (error && error->message) text += error->message;
  if (debug) {
    if (!text.empty()) text += " ";
    text += debug;
  }
  std::transform(text.begin(), text.end(), text.begin(),
                 [](unsigned char c) { return std::tolower(c); });
  return text.find("alsa") != std::string::npos &&
         (text.find("error 524") != std::string::npos ||
          text.find("not supported") != std::string::npos);
}

// playbin3's playsink posts this right after a failed ALSA open.
bool IsAudioSinkNotWorking(const GError* error) {
  if (!error || !error->message) return false;
  const std::string text = error->message;
  return text.find("audiosink") != std::string::npos &&
         text.find("not working") != std::string::npos;
}

bool IsAlsaDeviceBusy(const GError* error, const gchar* debug) {
  std::string text;
  if (error && error->message) text += error->message;
  if (debug) {
    if (!text.empty()) text += " ";
    text += debug;
  }
  std::transform(text.begin(), text.end(), text.begin(),
                 [](unsigned char c) { return std::tolower(c); });
  return (text.find("alsasink") != std::string::npos ||
          text.find("audio_alsa") != std::string::npos ||
          text.find("alsa") != std::string::npos) &&
         (text.find("busy") != std::string::npos ||
          text.find("ebusy") != std::string::npos ||
          text.find("could not open audio device") != std::string::npos);
}

// Stable machine prefix on the error string handed to Flutter when the channel
// is not currently broadcasting — i.e. the origin serves a 200 but the body is
// empty or truncated so GStreamer cannot detect a container type. On device
// this manifests as "ERROR from typefindelementN: Stream doesn't contain
// enough data." (device log 2026-08-03 19:46:50-19:46:51). Distinct from the
// network error case: retrying with the same network won't help, because it's
// the origin/channel that has no signal to serve. Dart side renders a
// "This channel is currently not available" screen instead of the network UI.
constexpr char kChannelUnavailablePrefix[] = "CHANNEL_UNAVAILABLE: ";

// Pathological-preroll detector. Fires when total bytes fetched at the http
// source pad grew by less than kPathologicalPrerollMinDeltaBytes over
// kPathologicalPrerollNoProgressSecs of wallclock. Bytes-based instead of
// buffered-seconds-based because a downstream throttle (multiqueue limits,
// decoder backpressure) can freeze the buffered-seconds signal while the
// network is delivering fine — device log 2026-07-31 09:37 saw buffer
// plateau at 5 s while throughput averaged ~4 Mbps, an obvious false
// pathological signal by the old rule. Bytes-in only sees the network.
//
// 500 KB in 25 s = ~160 kbps sustained — well under even the 240p rung's
// 550 kbps. Any working link fetches more than that; only a genuinely dead
// or captive-portal-blocked network trips this floor.
constexpr int kPathologicalPrerollWarmupSecs = 5;
constexpr int kPathologicalPrerollNoProgressSecs = 25;
constexpr uint64_t kPathologicalPrerollMinDeltaBytes = 500 * 1024;

// True when a GStreamer error/warning is an HTTP entitlement failure (401/403/
// 410) rather than a transient/network fault. souphttpsrc reports 401/403 as
// GST_RESOURCE_ERROR_NOT_AUTHORIZED; we also scan the message/debug text so a
// 410 Gone (channel pulled) or a differently-mapped status is still caught.
bool IsHttpUnavailable(GError* error, const gchar* debug) {
  if (error && error->domain == GST_RESOURCE_ERROR &&
      error->code == GST_RESOURCE_ERROR_NOT_AUTHORIZED) {
    return true;
  }
  std::string text;
  if (error && error->message) text += error->message;
  if (debug) {
    text += ' ';
    text += debug;
  }
  for (const char* token : {"401", "403", "410", "Unauthorized", "Forbidden"}) {
    if (text.find(token) != std::string::npos) return true;
  }
  return false;
}

// True when a GStreamer error indicates the origin returned an empty or
// truncated body such that GStreamer's typefind step could not detect a
// container type. On device the channel-not-broadcasting case shows up as
// a GST_STREAM_ERROR_TYPE_NOT_FOUND from the typefind element with message
// "Stream doesn't contain enough data." — different signal from a network
// fault (network is fine, origin is fine, but the channel has no bytes).
bool IsChannelUnavailable(GstMessage* message, GError* error,
                          const gchar* debug) {
  if (error && error->domain == GST_STREAM_ERROR &&
      error->code == GST_STREAM_ERROR_TYPE_NOT_FOUND) {
    return true;
  }
  const gchar* src_name = GST_MESSAGE_SRC(message)
                              ? GST_OBJECT_NAME(GST_MESSAGE_SRC(message))
                              : nullptr;
  if (src_name && std::string(src_name).find("typefind") != std::string::npos) {
    return true;
  }
  std::string text;
  if (error && error->message) text += error->message;
  if (debug) {
    text += ' ';
    text += debug;
  }
  if (text.find("doesn't contain enough data") != std::string::npos ||
      text.find("Can't typefind stream") != std::string::npos) {
    return true;
  }
  return false;
}

// Dump kernel/hardware state at freeze time. Baked in so we don't have to ask
// the user to run diagnostic shell commands after each freeze — the log
// contains the pre-crash kernel state on its own. Called from the watchdog
// thread right before the 30 s reconnect fires.
//
// Reads three sources, each cheap and non-blocking:
//  - /dev/kmsg: last ~80 lines of kernel ring buffer. Non-blocking O_RDONLY.
//    bcm2835-codec driver failures ("bcm2835-codec: OUTPUT queue starved",
//    VCHIQ mailbox timeouts, v4l2-mem2mem job-queue stalls) log here; a
//    silent decoder freeze usually leaves a fingerprint in the last few
//    entries.
//  - /sys/class/thermal/thermal_zone0/temp: current SoC temperature in
//    millidegrees C. Sustained 720p decode on a Pi 4 in an enclosed case can
//    push the SoC into thermal throttling, which can lock up the codec.
//  - vcgencmd get_throttled: reports current throttle flags (undervoltage,
//    thermal, frequency-capped). Read via popen — bounded output, small.
void DumpKernelFreezeDiagnostic() {
  std::cout << "FREEZE-DIAG: capturing kernel/hardware state" << std::endl;

  // /dev/kmsg: read last ~80 entries. The kmsg interface returns one record
  // per read() and never blocks when opened O_NONBLOCK. We collect all
  // available records, then print the tail.
  std::vector<std::string> kmsg_lines;
  int fd = open("/dev/kmsg", O_RDONLY | O_NONBLOCK);
  if (fd >= 0) {
    lseek(fd, 0, SEEK_DATA);  // start from the current tail, not the beginning
    char buf[8192];
    for (int i = 0; i < 512; ++i) {
      ssize_t n = read(fd, buf, sizeof(buf) - 1);
      if (n <= 0) break;
      buf[n] = '\0';
      kmsg_lines.emplace_back(buf, n);
    }
    close(fd);
    constexpr size_t kMaxLines = 80;
    size_t start =
        kmsg_lines.size() > kMaxLines ? kmsg_lines.size() - kMaxLines : 0;
    std::cout << "FREEZE-DIAG: /dev/kmsg last " << (kmsg_lines.size() - start)
              << " lines:" << std::endl;
    for (size_t i = start; i < kmsg_lines.size(); ++i) {
      // Each record is "<priority>,<seq>,<time>,<flags>;<text>\n<key=val>*"
      // Only print up to the first newline for brevity.
      std::string& line = kmsg_lines[i];
      auto nl = line.find('\n');
      std::cout << "FREEZE-DIAG:   " << line.substr(0, nl) << std::endl;
    }
  } else {
    std::cout << "FREEZE-DIAG: /dev/kmsg unavailable (errno=" << errno << ")"
              << std::endl;
  }

  // Thermal zone (temperature in millidegrees C).
  std::ifstream tf("/sys/class/thermal/thermal_zone0/temp");
  if (tf.is_open()) {
    int millideg = 0;
    tf >> millideg;
    std::cout << "FREEZE-DIAG: SoC temperature: " << (millideg / 1000.0) << " C"
              << std::endl;
  }

  // vcgencmd get_throttled: reports throttling flags. Bounded, short output.
  FILE* fp = popen("vcgencmd get_throttled 2>/dev/null", "r");
  if (fp) {
    char line[256];
    if (fgets(line, sizeof(line), fp)) {
      std::string s(line);
      if (!s.empty() && s.back() == '\n') s.pop_back();
      std::cout << "FREEZE-DIAG: " << s << std::endl;
    }
    pclose(fp);
  }
}

// Box capability report, written once per process after gst_init so the app
// (and support) can see what this device can play without starting a stream.
constexpr char kCodecCapabilitiesPath[] = "/appdata/codec_capabilities.json";

struct FactoryMatch {
  std::vector<std::string> names;  // highest rank first
  bool hardware = false;
};

// Element factories of `type` whose sink pad accepts `caps_str`.
FactoryMatch FindFactoriesAccepting(GstElementFactoryListType type,
                                    const char* caps_str) {
  FactoryMatch match;
  GList* all = gst_element_factory_list_get_elements(type, GST_RANK_MARGINAL);
  GstCaps* caps = gst_caps_from_string(caps_str);
  GList* hits = gst_element_factory_list_filter(all, caps, GST_PAD_SINK, FALSE);
  hits = g_list_sort(hits, gst_plugin_feature_rank_compare_func);
  for (GList* l = hits; l; l = l->next) {
    auto* factory = GST_ELEMENT_FACTORY(l->data);
    match.names.emplace_back(
        gst_plugin_feature_get_name(GST_PLUGIN_FEATURE(factory)));
    const gchar* klass =
        gst_element_factory_get_metadata(factory, GST_ELEMENT_METADATA_KLASS);
    if (klass && std::strstr(klass, "Hardware")) match.hardware = true;
  }
  gst_plugin_feature_list_free(hits);
  gst_caps_unref(caps);
  gst_plugin_feature_list_free(all);
  return match;
}

bool HasFactory(const char* name) {
  GstElementFactory* factory = gst_element_factory_find(name);
  if (!factory) return false;
  gst_object_unref(factory);
  return true;
}

std::string JsonString(const std::string& value) {
  std::string out = "\"";
  for (const char c : value) {
    if (c == '"' || c == '\\') {
      out += '\\';
      out += c;
    } else if (static_cast<unsigned char>(c) >= 0x20) {
      out += c;
    }
  }
  return out + "\"";
}

std::string JsonStringArray(const std::vector<std::string>& values) {
  std::string out = "[";
  for (size_t i = 0; i < values.size(); ++i) {
    if (i > 0) out += ", ";
    out += JsonString(values[i]);
  }
  return out + "]";
}

void WriteCodecCapabilities() {
  // H.264: any video decoder that accepts it, hardware (v4l2h264dec) or not.
  const FactoryMatch h264 = FindFactoriesAccepting(
      static_cast<GstElementFactoryListType>(
          GST_ELEMENT_FACTORY_TYPE_DECODER |
          GST_ELEMENT_FACTORY_TYPE_MEDIA_VIDEO),
      "video/x-h264");
  // AV1: same check. The Pi 4 has no AV1 hardware decoder, so expect either
  // nothing or software decoders only (dav1ddec, av1dec, avdec_av1).
  const FactoryMatch av1 = FindFactoriesAccepting(
      static_cast<GstElementFactoryListType>(
          GST_ELEMENT_FACTORY_TYPE_DECODER |
          GST_ELEMENT_FACTORY_TYPE_MEDIA_VIDEO),
      "video/x-av1");
  std::vector<std::string> hls_demuxers;
  for (const char* name : {"hlsdemux2", "hlsdemux"}) {
    if (HasFactory(name)) hls_demuxers.emplace_back(name);
  }

  char timestamp[32] = "";
  const std::time_t now = std::time(nullptr);
  std::tm utc{};
  if (gmtime_r(&now, &utc)) {
    std::strftime(timestamp, sizeof(timestamp), "%Y-%m-%dT%H:%M:%SZ", &utc);
  }
  gchar* gst_version = gst_version_string();

  std::string json = "{\n";
  json += "  \"generated_at\": " + JsonString(timestamp) + ",\n";
  json += "  \"gstreamer_version\": " +
          JsonString(gst_version ? gst_version : "") + ",\n";
  json += "  \"h264\": {\"supported\": ";
  json += h264.names.empty() ? "false" : "true";
  json += ", \"hardware\": ";
  json += h264.hardware ? "true" : "false";
  json += ", \"decoders\": " + JsonStringArray(h264.names) + "},\n";
  json += "  \"av1\": {\"supported\": ";
  json += av1.names.empty() ? "false" : "true";
  json += ", \"hardware\": ";
  json += av1.hardware ? "true" : "false";
  json += ", \"decoders\": " + JsonStringArray(av1.names) + "},\n";
  json += "  \"hls_demuxers\": " + JsonStringArray(hls_demuxers) + "\n";
  json += "}\n";
  g_free(gst_version);

  std::cout << "CODEC-CAPS: h264=" << (h264.names.empty() ? "no" : "yes")
            << (h264.hardware ? " (hardware)" : "")
            << " av1=" << (av1.names.empty() ? "no" : "yes")
            << (av1.hardware ? " (hardware)" : "")
            << " hls_demuxers=" << hls_demuxers.size() << std::endl;

  // Write to a temp file, fsync, then rename, so a power cut mid-write never
  // leaves a truncated file behind for the app to choke on.
  const std::string tmp_path = std::string(kCodecCapabilitiesPath) + ".tmp";
  FILE* fp = std::fopen(tmp_path.c_str(), "w");
  if (!fp) {
    std::cerr << "CODEC-CAPS: cannot write " << tmp_path << ": "
              << std::strerror(errno) << std::endl;
    return;
  }
  const bool written =
      std::fwrite(json.data(), 1, json.size(), fp) == json.size() &&
      std::fflush(fp) == 0 && fsync(fileno(fp)) == 0;
  std::fclose(fp);
  if (!written || std::rename(tmp_path.c_str(), kCodecCapabilitiesPath) != 0) {
    std::cerr << "CODEC-CAPS: failed to save " << kCodecCapabilitiesPath << ": "
              << std::strerror(errno) << std::endl;
    std::remove(tmp_path.c_str());
    return;
  }
  std::cout << "CODEC-CAPS: saved " << kCodecCapabilitiesPath << std::endl;
}
}  // namespace

GstVideoPlayer::GstVideoPlayer(
    const std::string& uri, std::unique_ptr<VideoPlayerStreamHandler> handler,
    std::vector<std::string> supported_video_codecs)
    : supported_video_codecs_(std::move(supported_video_codecs)),
      stream_handler_(std::move(handler)) {
  gst_.pipeline = nullptr;
  gst_.playbin = nullptr;
  gst_.video_convert = nullptr;
  gst_.video_sink = nullptr;
  gst_.output = nullptr;
  gst_.bus = nullptr;
  gst_.buffer = nullptr;

  uri_ = ParseUri(uri);

  for (auto& codec : supported_video_codecs_) {
    std::transform(codec.begin(), codec.end(), codec.begin(),
                   [](unsigned char value) { return std::tolower(value); });
  }
  supported_video_codecs_.erase(
      std::remove_if(supported_video_codecs_.begin(),
                     supported_video_codecs_.end(),
                     [](const std::string& codec) { return codec.empty(); }),
      supported_video_codecs_.end());
  if (supported_video_codecs_.empty()) {
    supported_video_codecs_.push_back("h264");
  }
  std::cout << "CODEC-POLICY: allowed video codecs=";
  for (size_t i = 0; i < supported_video_codecs_.size(); ++i) {
    if (i > 0) std::cout << ",";
    std::cout << supported_video_codecs_[i];
  }
  std::cout << std::endl;

  // Private startup metadata. The fragment never reaches the origin. It can
  // thread either (a) a measured throughput sample from its auth GET
  // (essentially free measurement — see StreamAuthenticationService), or
  // (b) the specific rung an earlier ABR_RESTART decided on. Parse the
  // fragment, strip it from the URI before playbin sees it. See
  // startup_kbps_hint_ comment in the header for the full protocol.
  //
  // Parse manually rather than pulling in a full URI library — the
  // fragment format is stable and simple, and this runs exactly once per
  // player construction.
  std::string pipeline_hint;  // from the fragment; applied after SOATV_PIPELINE
  {
    const std::string kMarker = "#soatv:";
    const auto pos = uri_.find(kMarker);
    if (pos != std::string::npos) {
      const std::string metadata = uri_.substr(pos + kMarker.size());
      const auto value_for = [&metadata](const std::string& key) {
        const std::string marker = key + "=";
        const auto start = metadata.find(marker);
        if (start == std::string::npos) return std::string();
        const auto value_start = start + marker.size();
        const auto end = metadata.find('&', value_start);
        return metadata.substr(value_start, end - value_start);
      };

      const std::string startup_kbps = value_for("startup_kbps");
      if (!startup_kbps.empty()) {
        try {
          startup_kbps_hint_ = static_cast<guint64>(std::stoull(startup_kbps));
        } catch (const std::exception& e) {
          std::cerr << "URI-STARTUP-HINT: failed to parse '" << startup_kbps
                    << "': " << e.what() << std::endl;
        }
      }

      const std::string trace = value_for("trace");
      if (!trace.empty()) startup_trace_id_ = trace;
      const std::string stream_type = value_for("stream_type");
      if (stream_type == "live" || stream_type == "onDemand") {
        stream_type_is_explicit_ = true;
        is_live_ = stream_type == "live";
        std::cout << "URI-STREAM-TYPE: explicit " << stream_type << std::endl;
      }
      pipeline_hint = value_for("pipeline");
      const std::string offset_ms = value_for("offset_ms");
      if (!offset_ms.empty()) {
        try {
          startup_elapsed_offset_ms_ = std::stoll(offset_ms);
        } catch (const std::exception& e) {
          std::cerr << "URI-STARTUP-HINT: failed to parse offset '" << offset_ms
                    << "': " << e.what() << std::endl;
        }
      }
      uri_.resize(pos);
    }
  }
  // playbin3 by default; SOATV_PIPELINE (box-wide) then the URI fragment (per
  // stream) can switch between "playbin" and "playbin3". Anything else is
  // ignored so a typo can't silently change the pipeline.
  const auto apply_pipeline_choice = [this](const std::string& value,
                                            const char* source) {
    if (value == "playbin3") {
      use_playbin3_ = true;
    } else if (value == "playbin") {
      use_playbin3_ = false;
    } else if (!value.empty()) {
      std::cerr << "PIPELINE: ignoring unknown " << source << " value '"
                << value << "' (expected playbin or playbin3)" << std::endl;
    }
  };
  if (const char* pipeline_env = std::getenv("SOATV_PIPELINE")) {
    apply_pipeline_choice(pipeline_env, "SOATV_PIPELINE");
  }
  apply_pipeline_choice(pipeline_hint, "#soatv:pipeline");
  abr_switching_enabled_ = kAbrSwitchingDefault;
  if (const char* abr_env = std::getenv("SOATV_ABR")) {
    const std::string value = abr_env;
    if (value == "on" || value == "1") {
      abr_switching_enabled_ = true;
    } else if (value == "off" || value == "0") {
      abr_switching_enabled_ = false;
    } else {
      std::cerr << "ABR: ignoring unknown SOATV_ABR value '" << value
                << "' (expected on or off)" << std::endl;
    }
  }
  if (const char* hold_env = std::getenv("SOATV_UNDERRUN_PAUSE")) {
    const std::string value = hold_env;
    if (value == "off" || value == "0") {
      underrun_hold_enabled_ = false;
    } else if (value != "on" && value != "1") {
      std::cerr << "UNDERRUN: ignoring unknown SOATV_UNDERRUN_PAUSE value '"
                << value << "' (expected on or off)" << std::endl;
    }
  }
  std::cout << "UNDERRUN: live underrun hold "
            << (underrun_hold_enabled_ ? "enabled" : "disabled")
            << " (SOATV_UNDERRUN_PAUSE)" << std::endl;
  if (!abr_switching_enabled_) {
    std::cout << "ABR: switching OFF — rendition pinned at "
              << kPinnedConnSpeedKbps << "kbps / max " << kPinnedMaxVideoWidth
              << "x" << kPinnedMaxVideoHeight << " (SOATV_ABR=on re-enables)"
              << std::endl;
  }
  // URI-based live hint. Defense-in-depth: hlsdemux is supposed to classify
  // the stream as live during Preroll (returns GST_STATE_CHANGE_NO_PREROLL),
  // which flips is_live_=true there. But that only fires when the media
  // playlist has an affirmative live marker (#EXT-X-PLAYLIST-TYPE:EVENT or
  // similar). Our origin currently serves a playlist with a sliding
  // #EXT-X-MEDIA-SEQUENCE (technically live) but NO affirmative type
  // marker — device logs confirmed hlsdemux classified the stream as VOD
  // classified it as VOD, is_live_ stayed false, and every live-guard
  // (Pause block, SetSeek live-ignore, EOS drop) fell through. The
  // pipeline paused on spurious lifecycle events, then hlsdemux
  // re-selected the earliest segment in the sliding window on resume,
  // visible as "video repeating".
  //
  // Trust the URL path when it contains /live/ (soatv's authenticated
  // stream URL for a live channel always has this segment: e.g.
  // https://ev-edgecache.soa.africa/edge/stream/live/<channel-id>...
  // pattern). Preroll's NO_PREROLL check still runs and can also flip
  // is_live_=true; whichever signal fires first wins.
  if (!stream_type_is_explicit_ && uri_.find("/live/") != std::string::npos) {
    is_live_ = true;
    std::cout << "URI-LIVE-HINT: /live/ path detected — is_live_=true "
                 "before preroll"
              << std::endl;
  }
  LogPlaybackStartup("native_initialization_started");

  if (!CreatePipeline()) {
    std::cerr << "Failed to create a pipeline" << std::endl;
    DestroyPipeline();
    return;
  }
  LogPlaybackStartup("pipeline_created");
}

void GstVideoPlayer::LogPlaybackStartup(const char* stage,
                                        const std::string& details) const {
  const auto native_elapsed =
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now() - startup_started_at_)
          .count();
  std::cout << "[PlaybackStartup] trace=" << startup_trace_id_
            << " stage=" << stage
            << " totalMs=" << (startup_elapsed_offset_ms_ + native_elapsed)
            << " nativeMs=" << native_elapsed
            << " media=video stream=" << (is_live_ ? "live" : "onDemand");
  if (!details.empty()) std::cout << " " << details;
  std::cout << std::endl;
}

GstVideoPlayer::~GstVideoPlayer() {
#ifdef USE_EGL_IMAGE_DMABUF
  UnrefEGLImage();
#endif  // USE_EGL_IMAGE_DMABUF
  // Do NOT call Stop() here: the PAUSED->READY transition tries to deactivate
  // the v4l2 buffer pools while gst_.buffer still holds one of their buffers,
  // orphaning the pool and leaking its CMA memory on every teardown.
  // DestroyPipeline() releases the held buffer first, then goes to NULL.
  DestroyPipeline();
}

// static
void GstVideoPlayer::GstLibraryLoad() {
  InstallTimestampedLogging();
  gst_init(NULL, NULL);
  WriteCodecCapabilities();
}

// static
void GstVideoPlayer::GstLibraryUnload() {
  gst_deinit();
  UninstallTimestampedLogging();
}

bool GstVideoPlayer::Init() {
  LogPlaybackStartup("native_init_called");
  if (!gst_.pipeline) {
    return false;
  }

  if (!Preroll()) {
    DestroyPipeline();
    return false;
  }
  LogPlaybackStartup("native_preroll_completed");

  // With sync=TRUE, fakesink only delivers frames once the pipeline clock is
  // running (PLAYING state). Live HLS prerolls with NO_PREROLL so sinks never
  // receive a buffer in PAUSED. Advance to PLAYING now so the V4L2 hardware
  // decoder starts producing frames and HandoffHandler can capture real
  // dimensions before OnNotifyInitialized() is sent to Flutter.
  //
  // Preroll audio-mute: because we transition to PLAYING before the preroll
  // gate below is satisfied, the audio branch would otherwise play the first
  // buffered seconds of audio while the spinner is still up (visible mismatch
  // between UI and stream). Drive mute on our custom audio_volume_ element
  // (playbin's own "mute" no-ops on this pipeline — the custom audio bin
  // doesn't implement GstStreamVolume; playsink logs "No volume control
  // found / Volume/mute is not available"). Video is unaffected —
  // HandoffHandler still needs frames during the wait to capture dimensions.
  if (audio_volume_) {
    g_object_set(audio_volume_, "mute", TRUE, NULL);
  }
  play_state_requested_.store(true);
  if (is_live_) {
    std::cout << "Init: live stream stays in PLAYING after preroll"
              << std::endl;
  }
  if (gst_element_set_state(gst_.pipeline, GST_STATE_PLAYING) ==
      GST_STATE_CHANGE_FAILURE) {
    std::cerr << "Init: Failed to reach PLAYING state" << std::endl;
    play_state_requested_.store(false);
    DestroyPipeline();
    return false;
  }

  // Startup gate: wait for a real decoded video frame before returning to
  // Flutter. The pipeline is technically PLAYING here (fakesink+sync=TRUE
  // needs it so HandoffHandler can capture first-frame dimensions), but queue
  // buffering is only diagnostic. A full queue does not prove that the decoder
  // or video sink is making progress.
  {
    auto last_progress_log = std::chrono::steady_clock::now();
    double last_logged_secs = -1.0;
    // Pathological-preroll tracking. Watches BYTES fetched at the http source
    // pad, not buffered-seconds — downstream throttles (multiqueue limits,
    // decoder backpressure) can cap buffered-seconds long before the network
    // stops delivering (see device log 2026-07-31 09:37). Fires only when
    // fewer than kPathologicalPrerollMinDeltaBytes have arrived over
    // kPathologicalPrerollNoProgressSecs — a floor no working link crosses.
    const auto preroll_start = std::chrono::steady_clock::now();
    auto stall_check_time = preroll_start;
    uint64_t stall_check_bytes = 0;
    bool stall_check_armed = false;
    while (!error_notified_.load()) {
      gint64 position = 0;
      const bool has_position =
          gst_element_query_position(gst_.pipeline, GST_FORMAT_TIME, &position);

      double buffer_health_secs = -1.0;
      bool used_estimate = true;
      GstQuery* query = gst_query_new_buffering(GST_FORMAT_TIME);
      if (query && gst_element_query(gst_.pipeline, query)) {
        GstFormat format = GST_FORMAT_TIME;
        gint64 start = 0;
        gint64 stop = -1;
        gint64 estimated_total = -1;
        gst_query_parse_buffering_range(query, &format, &start, &stop,
                                        &estimated_total);
        if (format == GST_FORMAT_TIME && has_position && stop >= position) {
          buffer_health_secs = static_cast<double>(stop - position) /
                               static_cast<double>(GST_SECOND);
          used_estimate = false;
        }
      }
      if (query) gst_query_unref(query);

      const int pct = last_buffering_percent_.load();
      if (used_estimate && pct >= 0) {
        // Fallback: percent-derived estimate for diagnostics only. It must not
        // decide startup readiness because a full queue does not prove that a
        // decoded frame reached the video sink.
        buffer_health_secs = (static_cast<double>(pct) / 100.0) *
                             buffer_target_secs_.load();
      }

      const auto now = std::chrono::steady_clock::now();
      if (first_frame_ready_.load(std::memory_order_relaxed)) {
        std::cout << "PREROLL_WAIT: first video frame arrived — buffered="
                  << static_cast<int>(buffer_health_secs) << "s pct=" << pct
                  << (used_estimate ? " (est)" : "") << std::endl;
        break;
      }

      const auto startup_secs =
          std::chrono::duration_cast<std::chrono::seconds>(now - preroll_start)
              .count();
      if (startup_secs >= kFirstFrameStartupTimeoutSecs) {
        std::string msg =
            "Startup timeout: no decoded video frame within " +
            std::to_string(kFirstFrameStartupTimeoutSecs) + "s";
        std::cerr << msg << std::endl;
        bool expected = false;
        if (error_notified_.compare_exchange_strong(expected, true)) {
          last_error_ = msg;
          stream_handler_->OnNotifyError(msg);
        }
        break;
      }

      const auto since_log = std::chrono::duration_cast<std::chrono::seconds>(
                                 now - last_progress_log)
                                 .count();
      // Log/publish every ~1s so Dart has a live pulse and the health log has
      // a trail. Also fire whenever the value moved by >=1s so a rapid climb
      // on a fast link isn't hidden behind the 1s throttle.
      const bool moved =
          buffer_health_secs >= 0.0 &&
          (last_logged_secs < 0.0 ||
           std::abs(buffer_health_secs - last_logged_secs) >= 1.0);
      if (since_log >= 1 || moved) {
        std::cout << "PREROLL_WAIT: buffered="
                  << static_cast<int>(
                         buffer_health_secs >= 0.0 ? buffer_health_secs : 0.0)
                  << "s waiting-for-first-frame pct=" << pct
                  << (used_estimate ? " (est)" : "")
                  << std::endl;
        // Republish buffering percent so the Dart side has a pulse even on
        // sources whose BUFFERING messages are quiet between edges.
        if (pct >= 0) {
          stream_handler_->OnNotifyBufferingUpdate(pct);
        }
        last_progress_log = now;
        last_logged_secs = buffer_health_secs;
      }

      // Pathological-preroll detection. Watches BYTES fetched at the http
      // source pad. After the warmup window, arm a checkpoint. If fewer than
      // kPathologicalPrerollMinDeltaBytes have arrived since the checkpoint
      // within kPathologicalPrerollNoProgressSecs, the network is genuinely
      // dead (captive portal, DNS blackhole, sub-160 kbps sustained). Otherwise
      // advance the checkpoint. Fires NETWORK_TOO_SLOW so Dart can render the
      // check-connection UI.
      const auto secs_since_start =
          std::chrono::duration_cast<std::chrono::seconds>(now - preroll_start)
              .count();
      const uint64_t bytes_now =
          total_bytes_fetched_.load(std::memory_order_relaxed);
      if (secs_since_start >= kPathologicalPrerollWarmupSecs) {
        if (!stall_check_armed) {
          // Arm the first checkpoint at the end of the warmup window.
          stall_check_time = now;
          stall_check_bytes = bytes_now;
          stall_check_armed = true;
        } else if (bytes_now - stall_check_bytes >=
                   kPathologicalPrerollMinDeltaBytes) {
          // Meaningful bytes since the checkpoint — advance. The link is
          // delivering; any buffering-percent plateau is downstream, not
          // network. Preroll will clear on its own or the frame-arrival
          // watchdog will act after PLAYING.
          stall_check_time = now;
          stall_check_bytes = bytes_now;
        } else {
          const auto stall_secs =
              std::chrono::duration_cast<std::chrono::seconds>(now -
                                                               stall_check_time)
                  .count();
          if (stall_secs >= kPathologicalPrerollNoProgressSecs) {
            const uint64_t bytes_this_window = bytes_now - stall_check_bytes;
            std::string msg =
                std::string(kNetworkTooSlowPrefix) + "preroll stalled — only " +
                std::to_string(bytes_this_window / 1024) +
                "KB fetched in last " + std::to_string(stall_secs) + "s";
            std::cerr << msg << std::endl;
            bool expected = false;
            if (error_notified_.compare_exchange_strong(expected, true)) {
              last_error_ = msg;
              stream_handler_->OnNotifyError(msg);
            }
            break;
          }
        }
      }

      std::this_thread::sleep_for(std::chrono::milliseconds(kPrerollPollMs));
    }
  }
  LogPlaybackStartup(
      "startup_frame_gate_completed",
      "firstFrameReady=" +
          std::string(first_frame_ready_.load() ? "true" : "false") +
          " bufferPercent=" +
          std::to_string(last_buffering_percent_.load()));

  // Startup aborted by a fatal bus error or the first-frame timeout. Audio is
  // still muted here from the top of Init(); the pipeline is torn down
  // immediately below so no audio can leak.
  if (error_notified_.load()) {
    std::cerr << "Init: pipeline error during preroll — failing Init()"
              << std::endl;
    DestroyPipeline();
    return false;
  }

  // Keep the condition-variable wait as a race guard for a frame arriving
  // between the polling check above and this point. In the normal path the
  // frame gate has already completed; the timeout is only a final fallback.
  {
    std::unique_lock<std::mutex> lock(mutex_first_frame_);
    first_frame_cv_.wait_for(lock, std::chrono::seconds(5), [this] {
      return first_frame_ready_.load() || error_notified_.load();
    });
  }
  LogPlaybackStartup(
      "first_frame_wait_completed",
      std::string("frameReady=") +
          (first_frame_ready_.load() ? "true" : "false"));

  // Unmute audio only AFTER the first decoded frame has surfaced. Previously
  // the unmute happened when the startup gate opened, which was too early:
  // the very first video frame arrives a moment later, producing a visible
  // (audible) gap where sound plays over a still spinner. Moving the unmute
  // past first_frame_ready lines up audio start with picture start. On the
  // error path (fatal bus error before first frame), pipeline is torn down
  // below and audio stays muted throughout — no leak.
  if (audio_volume_ && first_frame_ready_.load()) {
    g_object_set(audio_volume_, "mute", mute_ ? TRUE : FALSE, NULL);
  }

  // A fatal error arrived before any frame did — the pipeline is dead, not
  // just slow. Returning true here previously told the caller Init succeeded
  // while the pipeline sat wedged at READY with zero frames forever; the
  // watchdog can't rescue this either, since its frame-stall check only runs
  // once state==PLAYING, which this path never reaches.
  if (error_notified_.load() && !first_frame_ready_.load()) {
    std::cerr << "Init: pipeline error before first frame — failing Init()"
              << std::endl;
    DestroyPipeline();
    return false;
  }

  // Complete init here (platform thread) if a frame arrived during the wait.
  // If we timed out, HandoffHandler will call OnNotifyInitialized() on the
  // first frame it delivers (deferred-init path).
  if (first_frame_ready_.load() && !initialized_.exchange(true)) {
    stream_handler_->OnNotifyInitialized();
    stream_handler_->OnNotifyPlaying(true);
  }

  StartWatchdog();
  // ABR engine RE-ENABLED on fix8-ABR. It was previously disabled because a
  // down-switch to the 480p rung crashed the HW ISP (S_FMT AB24 @ 854x480
  // fails when the converter's output format is renegotiated mid-stream). That
  // failure is now removed by pinning the ISP output geometry to a fixed
  // 1280x720 in CreatePipeline (see the sink-bin comment), so the ISP simply
  // scales a 480p rung up to 720p and its output S_FMT never changes. With the
  // switch made safe, the engine can once again drop rungs on genuine sustained
  // congestion instead of rebuffering on the top rung.
  StartAbrEngine();
  LogPlaybackStartup("native_init_completed");
  return true;
}

bool GstVideoPlayer::Play() {
  // Guard against post-teardown calls. Confirmed segfault path 2026-07-31
  // 12:04:53: a bus ERROR from videoconvert triggered DestroyPipeline (which
  // NULLs gst_.pipeline), while Dart's auto-resume was scheduled from the same
  // pause-event burst and reached us AFTER teardown. Passing NULL to
  // gst_element_set_state dereferences garbage → SIGSEGV at unmapped PC.
  // The Dart-side `_player != null` check doesn't help: the Dart handle
  // outlives the C++ pipeline. Returning false here turns the race into a
  // benign no-op; the reconnect flow rebuilds the pipeline from scratch.
  if (!gst_.pipeline) {
    std::cerr << "Play ignored: pipeline destroyed" << std::endl;
    return false;
  }
  play_state_requested_.store(true);
  if (underrun_hold_active_.load()) {
    // The pipeline is paused on purpose while a starved live stream refills;
    // forcing PLAYING now would restart the clock with nothing to play. The
    // watchdog resumes it once enough video has arrived.
    std::cout << "Play: underrun hold active — pipeline resumes when the "
                 "stream refills"
              << std::endl;
    stream_handler_->OnNotifyPlaying(true);
    return true;
  }
  if (gst_element_set_state(gst_.pipeline, GST_STATE_PLAYING) ==
      GST_STATE_CHANGE_FAILURE) {
    std::cerr << "Failed to change the state to PLAYING" << std::endl;
    play_state_requested_.store(false);
    return false;
  }

  if (is_live_) {
    std::cout << "Play: live stream confirmed as PLAYING" << std::endl;
  }
  stream_handler_->OnNotifyPlaying(true);
  return true;
}

bool GstVideoPlayer::Pause() {
  if (is_live_) {
    std::cout << "Pause ignored for live stream; keeping pipeline PLAYING"
              << std::endl;
    return true;
  }

  if (!gst_.pipeline) {
    std::cerr << "Pause ignored: pipeline destroyed" << std::endl;
    return false;
  }
  play_state_requested_.store(false);
  if (gst_element_set_state(gst_.pipeline, GST_STATE_PAUSED) ==
      GST_STATE_CHANGE_FAILURE) {
    std::cerr << "Failed to change the state to PAUSED" << std::endl;
    return false;
  }

  stream_handler_->OnNotifyPlaying(false);
  return true;
}

bool GstVideoPlayer::Stop() {
  if (!gst_.pipeline) {
    std::cerr << "Stop ignored: pipeline destroyed" << std::endl;
    return false;
  }
  play_state_requested_.store(false);
  // The watchdog sees playback is no longer requested and ends the hold
  // without resuming.
  underrun_hold_active_.store(false);
  if (gst_element_set_state(gst_.pipeline, GST_STATE_READY) ==
      GST_STATE_CHANGE_FAILURE) {
    std::cerr << "Failed to change the state to READY" << std::endl;
    return false;
  }

  stream_handler_->OnNotifyPlaying(false);
  return true;
}

bool GstVideoPlayer::SetVolume(double volume) {
  if (!gst_.playbin) {
    return false;
  }

  volume = std::clamp(volume, 0.0, 1.0);
  volume_ = volume;
  g_object_set(gst_.playbin, "volume", volume, NULL);
  if (audio_volume_) {
    g_object_set(audio_volume_, "volume", volume, NULL);
  }
  return true;
}

bool GstVideoPlayer::SetPlaybackRate(double rate) {
  if (!gst_.playbin || !gst_.pipeline) {
    return false;
  }

  if (rate <= 0) {
    std::cerr << "Rate " << rate << " is not supported" << std::endl;
    return false;
  }

  // No-op when the rate isn't actually changing (the common case: the Flutter
  // side calls setPlaybackSpeed(1.0) on init/resume). Seeking to set the same
  // rate is pointless and, on a LIVE stream, the seek ALWAYS fails
  // ("Failed to set playback rate to 1 (gst_element_seek failed)") — and if the
  // caller treats that failure as fatal it can blank a reconnect instead of
  // recovering. Returning success without seeking avoids both.
  if (rate == playback_rate_) {
    return true;
  }

  auto position = GetCurrentPosition();
  if (position < 0) {
    return false;
  }

  if (!gst_element_seek(gst_.pipeline, rate, GST_FORMAT_TIME,
                        GST_SEEK_FLAG_FLUSH, GST_SEEK_TYPE_SET,
                        position * GST_MSECOND, GST_SEEK_TYPE_SET,
                        GST_CLOCK_TIME_NONE)) {
    std::cerr << "Failed to set playback rate to " << rate
              << " (gst_element_seek failed)" << std::endl;
    return false;
  }

  playback_rate_ = rate;
  mute_ = (rate < 0.5 || rate > 2);
  g_object_set(gst_.playbin, "mute", mute_, NULL);

  return true;
}

bool GstVideoPlayer::SetSeek(int64_t position) {
  std::lock_guard<std::mutex> seek_lock(seek_mutex_);
  if (!gst_.pipeline) {
    return false;
  }
  // Ignore ALL seeks on live streams. The base video_player package's
  // VideoPlayerController.play() has a "if (value.position == value.duration)
  // seekTo(0)" line that fires on the auto-resume after a spurious app-
  // lifecycle pause (cage-less GBM backend on Pi4 emits AppLifecycleState.
  // paused every ~28 s with no matching resume). On live HLS, seeking to 0
  // with GST_SEEK_FLAG_FLUSH restarts hlsdemux at the earliest position in
  // the sliding-window playlist — visible as the video "repeating itself"
  // by 10-30 s. Different HLS servers/manifests fall back differently, which
  // is why the bug is channel-specific.
  //
  // A live stream has no seekable timeline anyway (the "duration" reported by
  // playbin is the current sliding-window depth, not an addressable range).
  // Report this as a successful no-op: play() can issue its own seekTo(0), and
  // surfacing an error here would incorrectly fail live-player startup even
  // though the application never requested a seek.
  if (is_live_) {
    std::cout << "SetSeek ignored for live stream (position=" << position
              << "ms)" << std::endl;
    return true;
  }

  const int64_t duration = GetDuration();
  if (duration <= 0) {
    // video_player's play() seeks to zero when its initial position and
    // duration are both zero. During startup the native duration may not be
    // queryable yet, so accept that framework-generated request as a no-op.
    // Non-zero VOD seeks still fail until a real duration is available.
    if (position == 0) {
      std::cout << "SetSeek ignored: startup seek-to-zero before duration is "
                   "available"
                << std::endl;
      return true;
    }
    std::cerr << "SetSeek rejected: duration unavailable" << std::endl;
    return false;
  }
  position = std::clamp<int64_t>(position, 0, duration);

  GstQuery* seeking_query = gst_query_new_seeking(GST_FORMAT_TIME);
  gboolean seekable = FALSE;
  if (seeking_query && gst_element_query(gst_.pipeline, seeking_query)) {
    GstFormat format = GST_FORMAT_TIME;
    gint64 start = 0;
    gint64 end = 0;
    gst_query_parse_seeking(seeking_query, &format, &seekable, &start, &end);
  }
  if (seeking_query) gst_query_unref(seeking_query);
  if (!seekable) {
    std::cerr << "SetSeek rejected: stream is not seekable" << std::endl;
    return false;
  }

  seek_target_ms_.store(position);
  last_known_position_ms_.store(position);
  seek_in_progress_.store(true);
  last_seek_started_ticks_.store(
      std::chrono::steady_clock::now().time_since_epoch().count());
  auto nanosecond = position * GST_MSECOND;
  if (!gst_element_seek(
          gst_.pipeline, playback_rate_, GST_FORMAT_TIME,
          (GstSeekFlags)(GST_SEEK_FLAG_FLUSH | GST_SEEK_FLAG_KEY_UNIT),
          GST_SEEK_TYPE_SET, nanosecond, GST_SEEK_TYPE_NONE,
          GST_CLOCK_TIME_NONE)) {
    seek_in_progress_.store(false);
    std::cerr << "Failed to seek " << nanosecond << std::endl;
    return false;
  }
  std::cout << "SEEK: accepted target=" << position << "ms" << std::endl;
  return true;
}

int64_t GstVideoPlayer::GetDuration() {
  if (!gst_.pipeline) {
    return -1;
  }
  GstFormat fmt = GST_FORMAT_TIME;
  gint64 duration_msec;
  if (!gst_element_query_duration(gst_.pipeline, fmt, &duration_msec)) {
    std::cerr << "Failed to get duration" << std::endl;
    return -1;
  }
  duration_msec /= GST_MSECOND;
  last_known_duration_ms_.store(duration_msec);
  return duration_msec;
}

int64_t GstVideoPlayer::GetCurrentPosition() {
  if (!gst_.pipeline) {
    return 0;
  }
  gint64 position = 0;

  // Sometimes we get an error when playing streaming videos.
  if (!gst_element_query_position(gst_.pipeline, GST_FORMAT_TIME, &position)) {
    return last_known_position_ms_.load();
  }

  const int64_t position_ms = position / GST_MSECOND;
  if (seek_in_progress_.load()) {
    return seek_target_ms_.load();
  }
  last_known_position_ms_.store(position_ms);

  // TODO: We need to handle this code in the proper plase.
  // The VideoPlayer plugin doesn't have a main loop, so EOS message
  // received from GStreamer cannot be processed directly in a callback
  // function. This is because the event channel message of playback complettion
  // needs to be thrown in the main thread.
  {
    std::unique_lock<std::mutex> lock(mutex_event_completed_);
    if (is_completed_) {
      is_completed_ = false;
      lock.unlock();

      if (auto_repeat_) {
        SetSeek(0);
      } else {
        stream_handler_->OnNotifyCompleted();
      }
    }
  }

  return position_ms;
}

#ifdef USE_EGL_IMAGE_DMABUF
void* GstVideoPlayer::GetEGLImage(void* egl_display, void* egl_context) {
  // This runs from Flutter's raster thread. A frame handoff may briefly own
  // the writer lock; dropping one presentation frame is preferable to
  // blocking the entire UI (and delaying remote-driven overlays).
  std::shared_lock<std::shared_mutex> lock(mutex_buffer_, std::try_to_lock);
  if (!lock.owns_lock()) {
    frame_lock_busy_.fetch_add(1, std::memory_order_relaxed);
    return nullptr;
  }
  if (!gst_.buffer) {
    return nullptr;
  }

  GstMemory* memory = gst_buffer_peek_memory(gst_.buffer, 0);
  if (gst_is_dmabuf_memory(memory)) {
    UnrefEGLImage();

    gint fd = gst_dmabuf_memory_get_fd(memory);
    gst_gl_display_egl_ = gst_gl_display_egl_new_with_egl_display(
        reinterpret_cast<gpointer>(egl_display));
    gst_gl_ctx_ =
        gst_gl_context_new_wrapped(GST_GL_DISPLAY_CAST(gst_gl_display_egl_),
                                   reinterpret_cast<guintptr>(egl_context),
                                   GST_GL_PLATFORM_EGL, GST_GL_API_GLES2);

    gst_gl_context_activate(gst_gl_ctx_, TRUE);

    gst_egl_image_ =
        gst_egl_image_from_dmabuf(gst_gl_ctx_, fd, &gst_video_info_, 0, 0);
    return reinterpret_cast<void*>(gst_egl_image_get_image(gst_egl_image_));
  }
  return nullptr;
}

void GstVideoPlayer::UnrefEGLImage() {
  if (gst_egl_image_) {
    gst_egl_image_unref(gst_egl_image_);
    gst_object_unref(gst_gl_ctx_);
    gst_object_unref(gst_gl_display_egl_);
    gst_egl_image_ = NULL;
    gst_gl_ctx_ = NULL;
    gst_gl_display_egl_ = NULL;
  }
}
#endif  // USE_EGL_IMAGE_DMABUF

const uint8_t* GstVideoPlayer::GetFrameBuffer() {
#ifdef USE_EGL_IMAGE_DMABUF
  // When using DMA-BUF zero-copy, CPU-side framebuffer extraction is not used.
  // Callers should use GetEGLImage instead.
  return nullptr;
#else
  // This runs from Flutter's raster thread. Never wait for the streaming
  // thread to finish swapping buffers, so input and overlays stay responsive.
  // If a swap holds the lock, hand Flutter the previous frame again: returning
  // no frame makes the engine paint nothing for this texture on that refresh,
  // which shows as a black flash. pixels_ is raster-thread only, so re-
  // returning it needs no lock.
  std::shared_lock<std::shared_mutex> lock(mutex_buffer_, std::try_to_lock);
  if (!lock.owns_lock()) {
    frame_lock_busy_.fetch_add(1, std::memory_order_relaxed);
    if (pixels_ && frame_width_ > 0 && frame_height_ > 0) {
      if (frame_diag_enabled_.load(std::memory_order_relaxed)) {
        LogFlash("kind=reused_previous_frame reason=frame_swap_in_progress");
      }
      return reinterpret_cast<const uint8_t*>(pixels_.get());
    }
    if (frame_diag_enabled_.load(std::memory_order_relaxed)) {
      LogFlash("kind=no_frame reason=frame_swap_in_progress");
    }
    return nullptr;
  }
  if (!gst_.buffer || width_ <= 0 || height_ <= 0) {
    if (frame_diag_enabled_.load(std::memory_order_relaxed)) {
      LogFlash("kind=no_frame reason=no_decoded_frame");
    }
    return nullptr;
  }

  const size_t pixel_count =
      static_cast<size_t>(width_) * static_cast<size_t>(height_);
  if (pixel_count > pixels_capacity_) {
    pixels_.reset(new uint32_t[pixel_count]);
    pixels_capacity_ = pixel_count;
  }
  frame_width_ = width_;
  frame_height_ = height_;
  gst_buffer_extract(gst_.buffer, 0, pixels_.get(), pixel_count * 4);
  if (frame_diag_enabled_.load(std::memory_order_relaxed)) {
    ClassifyFrameForDiagnostics();
  }
  return reinterpret_cast<const uint8_t*>(pixels_.get());
#endif
}

// Raster thread, after the frame was copied into pixels_ (RGBA in memory).
// 64 samples on an 8x8 grid: cheap next to the ~17 ms copy. A real fade to
// black in the content also counts, so the FLASH start/end lines (a run of
// one or two refreshes between normal frames) matter more than the counts.
void GstVideoPlayer::ClassifyFrameForDiagnostics() {
  if (frame_width_ <= 0 || frame_height_ <= 0 || !pixels_) return;
  const auto* px = reinterpret_cast<const uint8_t*>(pixels_.get());
  bool all_dark = true;
  bool all_clear = true;
  for (int gy = 0; gy < 8; ++gy) {
    for (int gx = 0; gx < 8; ++gx) {
      const size_t x = static_cast<size_t>((2 * gx + 1) * frame_width_ / 16);
      const size_t y = static_cast<size_t>((2 * gy + 1) * frame_height_ / 16);
      const uint8_t* p = px + (y * static_cast<size_t>(frame_width_) + x) * 4;
      if (p[0] >= 16 || p[1] >= 16 || p[2] >= 16) all_dark = false;
      if (p[3] != 0) all_clear = false;
    }
  }
  const int kind = all_clear ? 2 : (all_dark ? 1 : 0);
  if (kind == 1) black_frames_.fetch_add(1, std::memory_order_relaxed);
  if (kind == 2) transparent_frames_.fetch_add(1, std::memory_order_relaxed);

  static const char* const kKindNames[] = {"normal", "black", "transparent"};
  if (kind != bad_frame_kind_) {
    if (bad_frame_kind_ != 0) {
      LogFlash(std::string("kind=") + kKindNames[bad_frame_kind_] +
               " ended after " + std::to_string(bad_frame_run_) +
               " refreshes");
    }
    if (kind != 0) {
      LogFlash(std::string("kind=") + kKindNames[kind] +
               " started frame=" +
               std::to_string(
                   frames_handed_off_.load(std::memory_order_relaxed)));
    }
    bad_frame_kind_ = kind;
    bad_frame_run_ = 0;
  }
  if (kind != 0) ++bad_frame_run_;
}

// Raster thread only. At most 5 FLASH lines per second so a burst can't
// flood the log; the next printed line reports how many were dropped.
void GstVideoPlayer::LogFlash(const std::string& detail) {
  const int64_t now_sec = std::chrono::duration_cast<std::chrono::seconds>(
                              std::chrono::steady_clock::now()
                                  .time_since_epoch())
                              .count();
  if (now_sec != flash_window_sec_) {
    flash_window_sec_ = now_sec;
    flash_lines_in_window_ = 0;
  }
  if (++flash_lines_in_window_ > 5) {
    ++flash_suppressed_;
    return;
  }
  std::cout << "FLASH: " << detail;
  if (flash_suppressed_ > 0) {
    std::cout << " (suppressed " << flash_suppressed_ << " earlier)";
    flash_suppressed_ = 0;
  }
  std::cout << std::endl;
}

// static
void GstVideoPlayer::LogSocState() {
  std::string temp = "unavailable";
  std::ifstream tf("/sys/class/thermal/thermal_zone0/temp");
  int millideg = 0;
  if (tf >> millideg) {
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%.1fC", millideg / 1000.0);
    temp = buf;
  }
  std::string mhz = "unavailable";
  std::ifstream ff("/sys/devices/system/cpu/cpu0/cpufreq/scaling_cur_freq");
  long khz = 0;
  if (ff >> khz) mhz = std::to_string(khz / 1000);
  // throttled=0x0 means no undervoltage, frequency cap or thermal throttle
  // now or since boot. vcgencmd may be missing on minimal images.
  std::string throttled = "unavailable";
  if (FILE* fp = popen("vcgencmd get_throttled 2>/dev/null", "r")) {
    char line[64];
    if (fgets(line, sizeof(line), fp)) {
      std::string s(line);
      if (!s.empty() && s.back() == '\n') s.pop_back();
      const auto eq = s.find('=');
      throttled = eq == std::string::npos ? s : s.substr(eq + 1);
    }
    pclose(fp);
  }
  std::cout << "SOC: temp=" << temp << " cpu_mhz=" << mhz
            << " throttled=" << throttled << std::endl;
}

// Pick an ALSA device for audio output by detecting which HDMI connector is
// physically connected via DRM, then mapping back to the matching ALSA card.
// DRM connector "HDMI-A-N" pairs with ALSA card id "vc4hdmi{N-1}".
// Falls back to plughw:0,0 (3.5mm jack on Pi) if no HDMI is connected.
// hdmi_force_hotplug=1 / video=HDMI-A-1:...D make the connector report
// "connected" even with no display attached. The vc4 HDMI audio driver then
// has no EDID, decides the sink can't play audio and fails the PCM open with
// ENOTSUPP (524). Only a non-empty EDID proves a real display is attached.
static bool HdmiHasEdid(int hdmi_idx) {
  char pattern[64];
  std::snprintf(pattern, sizeof(pattern), "/sys/class/drm/card*-HDMI-A-%d/edid",
                hdmi_idx);
  glob_t g{};
  bool has_edid = false;
  if (glob(pattern, 0, nullptr, &g) == 0) {
    for (size_t i = 0; i < g.gl_pathc && !has_edid; ++i) {
      std::ifstream f(g.gl_pathv[i], std::ios::binary);
      has_edid = f && f.get() != std::char_traits<char>::eof();
    }
  }
  globfree(&g);
  return has_edid;
}

static std::string PickAudioDevice() {
  for (int hdmi_idx = 1; hdmi_idx <= 4; ++hdmi_idx) {
    char pattern[64];
    std::snprintf(pattern, sizeof(pattern),
                  "/sys/class/drm/card*-HDMI-A-%d/status", hdmi_idx);
    glob_t g{};
    if (glob(pattern, 0, nullptr, &g) != 0) {
      globfree(&g);
      continue;
    }
    bool connected = false;
    for (size_t i = 0; i < g.gl_pathc; ++i) {
      std::ifstream f(g.gl_pathv[i]);
      std::string status;
      if (f && std::getline(f, status) && status == "connected") {
        connected = true;
        break;
      }
    }
    globfree(&g);
    if (!connected) continue;
    if (!HdmiHasEdid(hdmi_idx)) {
      std::cout << "PickAudioDevice: HDMI-A-" << hdmi_idx
                << " reports connected but has no EDID (forced hotplug, no "
                   "display) — skipping HDMI audio"
                << std::endl;
      continue;
    }

    char target[16];
    std::snprintf(target, sizeof(target), "vc4hdmi%d", hdmi_idx - 1);
    for (int card = 0; card < 32; ++card) {
      char id_path[64];
      std::snprintf(id_path, sizeof(id_path), "/proc/asound/card%d/id", card);
      std::ifstream f(id_path);
      std::string id;
      if (f && std::getline(f, id) && id == target) {
        char dev[32];
        std::snprintf(dev, sizeof(dev), "plughw:%d,0", card);
        std::cout << "PickAudioDevice: HDMI-A-" << hdmi_idx
                  << " connected, ALSA card " << card << " (" << id << ") -> "
                  << dev << std::endl;
        return dev;
      }
    }
    std::cerr << "PickAudioDevice: HDMI-A-" << hdmi_idx
              << " connected but no ALSA card matching '" << target << "' found"
              << std::endl;
  }
  std::cout << "PickAudioDevice: No connected HDMI, falling back to plughw:0,0"
            << std::endl;
  return "plughw:0,0";
}

// Diagnostic: log the caps negotiated on either side of the ISP (v4l2convert)
// whenever they change. user_data is a static string tag identifying the pad.
// This reveals what actually happens across an ABR resolution switch: the sink
// pad shows the DECODER output (e.g. 854x480 vs 1280x720), the src pad shows
// what the ISP produces (pinned 1280x720 if the fixed-geometry hold works). If
// the sink changes to 854x480 while the src stays 1280x720, the ISP is being
// asked to upscale — and a cropped/zoomed picture then confirms it is NOT
// recomputing its scale for the new input (the crop bug we need to fix).
static GstPadProbeReturn IspCapsLogProbe(GstPad* /*pad*/, GstPadProbeInfo* info,
                                         gpointer user_data) {
  GstEvent* event = GST_PAD_PROBE_INFO_EVENT(info);
  if (event && GST_EVENT_TYPE(event) == GST_EVENT_CAPS) {
    GstCaps* caps = nullptr;
    gst_event_parse_caps(event, &caps);
    gchar* s = caps ? gst_caps_to_string(caps) : nullptr;
    std::cout << "ISP-CAPS[" << reinterpret_cast<const char*>(user_data)
              << "]: " << (s ? s : "(null)") << std::endl;
    if (s) g_free(s);
  }
  return GST_PAD_PROBE_OK;
}

static void SourceSetupCallback(GstElement* playbin, GstElement* source,
                                gpointer user_data) {
  auto* self = reinterpret_cast<GstVideoPlayer*>(user_data);
  const char* type_name = G_OBJECT_TYPE_NAME(source);
  std::cout << "SOURCE-SETUP: element=" << type_name << std::endl;

  if (g_strcmp0(type_name, "GstCurlHttpSrc") == 0) {
    GObjectClass* klass = G_OBJECT_GET_CLASS(source);

    // keep-alive=FALSE: do NOT reuse the HTTP connection across segment
    // requests. Device logs (2026-06-22) showed ~2 min of perfect playback
    // (buffer pinned at 100%) followed by a sudden buffer collapse 100%->9%
    // and a 30s frame freeze — the signature of a keep-alive socket that the
    // CDN edge silently recycled/half-closed. This build's curlhttpsrc is an
    // old version with neither low-speed-time nor connect-timeout, so it
    // cannot detect or abort the dead socket; the fetch just hangs until the
    // blunt total timeout. A fresh connection per segment means a recycled
    // socket can never poison the stream, and a single bad fetch fails in
    // isolation so hlsdemux can retry the next segment without a full
    // reconnect.
    //
    // timeout = CURLOPT_TIMEOUT: total transfer time per segment request.
    // Lowered 30s->12s so a hung fetch aborts and hlsdemux retries BEFORE the
    // 30s frame-stall watchdog tears the whole pipeline down. A healthy ~10s
    // 720p segment (~3.4 MB @ 2.75 Mbps) downloads well within 12s.
    g_object_set(source, "timeout", (gint)12, "compress", TRUE, "keep-alive",
                 FALSE, NULL);

    // connect-timeout = CURLOPT_CONNECTTIMEOUT: not present in all GStreamer
    // builds.
    if (g_object_class_find_property(klass, "connect-timeout")) {
      g_object_set(source, "connect-timeout", (gint)10, NULL);
      std::cout << "SOURCE-SETUP: curlhttpsrc connect-timeout=10s" << std::endl;
    } else {
      std::cout << "SOURCE-SETUP: curlhttpsrc connect-timeout unavailable (old "
                   "version)"
                << std::endl;
    }

    // low-speed-limit / low-speed-time: abort if rate stays below 200 B/s for
    // 15 s — catches partial-body hangs that CURLOPT_TIMEOUT alone misses.
    if (g_object_class_find_property(klass, "low-speed-time")) {
      g_object_set(source, "low-speed-time", (gint)15, "low-speed-limit",
                   (glong)200, NULL);
      std::cout
          << "SOURCE-SETUP: curlhttpsrc low-speed: <200B/s for 15s = abort"
          << std::endl;
    } else {
      std::cout
          << "SOURCE-SETUP: curlhttpsrc low-speed unavailable (old version)"
          << std::endl;
    }

    gint t = 0;
    g_object_get(source, "timeout", &t, NULL);
    std::cout << "SOURCE-SETUP: curlhttpsrc timeout=" << t << "s" << std::endl;

    if (!self->auth_headers_.all_headers.empty()) {
      GstStructure* headers = gst_structure_new_empty("extra-headers");
      for (const auto& [key, value] : self->auth_headers_.all_headers) {
        gst_structure_set(headers, key.c_str(), G_TYPE_STRING, value.c_str(),
                          NULL);
      }
      g_object_set(source, "extra-headers", headers, NULL);
      gst_structure_free(headers);
    }
  } else if (g_strcmp0(type_name, "GstSoupHTTPSrc") == 0) {
    GObjectClass* klass = G_OBJECT_GET_CLASS(source);
    std::cout << "SOURCE-SETUP: using souphttpsrc" << std::endl;

    // souphttpsrc's `timeout` is a BLOCKING-I/O (INACTIVITY) timeout: abort a
    // read that produces no data for N seconds. This is exactly what the old
    // curlhttpsrc could NOT do — curl only had a total-transfer cap, so a
    // segment fetch that TCP-connected then delivered nothing hung until the
    // blunt total timeout, draining the multiqueue and starving the decoder
    // (the recurring buffer-LOW source stall). With an inactivity timeout a
    // stalled fetch dies in 5s and hlsdemux retries, while a slow-but-
    // PROGRESSING segment keeps data flowing and is NOT cut.
    // 15s, not 5s: this is an INACTIVITY timeout (abort a read with no data for
    // N seconds). HLS segments here are ~10s, and at the live edge a legitimate
    // wait for the next segment (or a CDN that holds the request open until the
    // segment is ready) can exceed 5s — a 5s timeout aborts that healthy fetch,
    // causing stutter and preventing the buffer from building. 15s is longer
    // than a segment but still well under the 30s frame-stall watchdog, so a
    // genuinely hung fetch still aborts+retries before a reconnect.
    g_object_set(source, "timeout", (guint)15, NULL);

    // TLS: this CDN previously failed soup's strict certificate check, which is
    // why the project switched to curl. Relax strict verification so soup can
    // connect (the CDN is known/trusted). If soup STILL cannot connect after
    // this, the TLS *backend* (glib-networking) is missing from the rootfs — an
    // image fix, and we revert to curl.
    if (g_object_class_find_property(klass, "ssl-strict")) {
      g_object_set(source, "ssl-strict", FALSE, NULL);
      std::cout << "SOURCE-SETUP: souphttpsrc ssl-strict=FALSE" << std::endl;
    }
    // Retry an aborted/failed fetch a few times before erroring upstream.
    if (g_object_class_find_property(klass, "retries")) {
      g_object_set(source, "retries", (gint)3, NULL);
    }
    // Fresh connection per request — avoid a CDN-recycled half-open socket
    // (same rationale as curl keep-alive=FALSE).
    if (g_object_class_find_property(klass, "keep-alive")) {
      g_object_set(source, "keep-alive", FALSE, NULL);
    }
    if (g_object_class_find_property(klass, "compress")) {
      g_object_set(source, "compress", TRUE, NULL);
    }

    guint st = 0;
    g_object_get(source, "timeout", &st, NULL);
    std::cout << "SOURCE-SETUP: souphttpsrc timeout=" << st
              << "s (inactivity/blocking-IO)" << std::endl;

    if (!self->auth_headers_.all_headers.empty()) {
      GstStructure* headers = gst_structure_new_empty("extra-headers");
      for (const auto& [key, value] : self->auth_headers_.all_headers) {
        gst_structure_set(headers, key.c_str(), G_TYPE_STRING, value.c_str(),
                          NULL);
      }
      g_object_set(source, "extra-headers", headers, NULL);
      gst_structure_free(headers);
    }
  }
}

void GstVideoPlayer::SetAuthHeaders(
    const std::map<std::string, std::string>& headers) {
  auth_headers_.all_headers = headers;
}

bool GstVideoPlayer::CreatePipeline() {
  GstRegistry* registry = gst_registry_get();

  // PREFER souphttpsrc: its `timeout` is a blocking-I/O (inactivity) timeout
  // that aborts a stalled-body fetch (TCP-connected but delivering no data) in
  // seconds, which the old curlhttpsrc cannot do (it only had a blunt total
  // transfer cap, so a stalled fetch hung long enough to drain the buffer and
  // starve the decoder = the recurring source stall). soup's earlier TLS
  // failure is worked around with ssl-strict=FALSE in SourceSetupCallback.
  // curl is kept as a LOWER-ranked fallback in case soup is unavailable.
  GstPluginFeature* curl_feature =
      gst_registry_lookup_feature(registry, "curlhttpsrc");
  GstPluginFeature* soup_feature =
      gst_registry_lookup_feature(registry, "souphttpsrc");
  if (soup_feature) {
    gst_plugin_feature_set_rank(soup_feature, GST_RANK_PRIMARY + 300);
    gst_object_unref(soup_feature);
  } else {
    std::cerr << "CreatePipeline: WARNING - souphttpsrc not found" << std::endl;
  }
  if (curl_feature) {
    gst_plugin_feature_set_rank(curl_feature, GST_RANK_PRIMARY + 200);
    gst_object_unref(curl_feature);
  } else {
    std::cerr << "CreatePipeline: WARNING - curlhttpsrc not found" << std::endl;
  }

  // Prefer hardware H.264 decode on the Pi.
  GstPluginFeature* v4l2_h264 =
      gst_registry_lookup_feature(registry, "v4l2h264dec");
  if (v4l2_h264) {
    gst_plugin_feature_set_rank(v4l2_h264, GST_RANK_PRIMARY + 300);
    gst_object_unref(v4l2_h264);
  }

  gst_.pipeline = gst_pipeline_new("pipeline");
  if (!gst_.pipeline) {
    std::cerr << "Failed to create a pipeline" << std::endl;
    return false;
  }

  gst_.playbin = gst_element_factory_make(
      use_playbin3_ ? "playbin3" : "playbin", "playbin");
  if (!gst_.playbin && use_playbin3_) {
    std::cerr << "PIPELINE: playbin3 unavailable, falling back to playbin"
              << std::endl;
    use_playbin3_ = false;
    gst_.playbin = gst_element_factory_make("playbin", "playbin");
  }
  if (!gst_.playbin) {
    std::cerr << "Failed to create playbin" << std::endl;
    return false;
  }
  std::cout << "PIPELINE: using " << (use_playbin3_ ? "playbin3" : "playbin")
            << std::endl;

  g_signal_connect(gst_.playbin, "source-setup",
                   G_CALLBACK(SourceSetupCallback), this);

  // ABR engine: catch hlsdemux as soon as decodebin creates it so the
  // throughput probe and connection-speed steering can attach to it.
  g_signal_connect(gst_.pipeline, "deep-element-added",
                   G_CALLBACK(DeepElementAddedHandler), this);

  // Video converter: prefer v4l2convert (hardware-accelerated) with RGBA
  // output, fall back to software videoconvert if unavailable. The HW ISP does
  // BOTH colour conversion (NV12->RGBA) and scaling, which is what lets us pin
  // a fixed output geometry below and survive ABR rendition switches.
  gst_.video_convert = gst_element_factory_make("v4l2convert", "videoconvert");
  if (!gst_.video_convert) {
    gst_.video_convert =
        gst_element_factory_make("videoconvert", "videoconvert");
  }
  if (!gst_.video_convert) {
    std::cerr << "Failed to create videoconvert" << std::endl;
    return false;
  }

  gst_.video_sink = gst_element_factory_make("fakesink", "videosink");
  if (!gst_.video_sink) {
    std::cerr << "Failed to create videosink" << std::endl;
    return false;
  }

  GstElement* video_queue = gst_element_factory_make("queue", "vqueue");
  if (!video_queue) {
    std::cerr << "Failed to create video queue" << std::endl;
    return false;
  }
  // Limit the queue size to prevent buffer accumulation after the hardware
  // decoder, which otherwise exhausts the Raspberry Pi's CMA (Contiguous Memory
  // Allocator) and floods the kernel with 'swiotlb buffer is full' errors.
  g_object_set(G_OBJECT(video_queue), "max-size-buffers", (guint)5,
               "max-size-bytes", (guint)0, "max-size-time", (guint64)0, NULL);

  gst_.output = gst_bin_new("output");
  if (!gst_.output) {
    std::cerr << "Failed to create output bin" << std::endl;
    return false;
  }

  gst_.bus = gst_pipeline_get_bus(GST_PIPELINE(gst_.pipeline));
  if (!gst_.bus) {
    std::cerr << "Failed to get bus" << std::endl;
    return false;
  }
  gst_bus_set_sync_handler(gst_.bus, HandleGstMessage, this, NULL);

  // sync=TRUE: fakesink paces video frames to the GStreamer clock, keeping
  // A/V in sync. async=TRUE (default): fakesink participates in preroll,
  // which is what we want — Init() waits for the first decoded frame before
  // calling OnNotifyInitialized().
  //
  // qos=TRUE + max-lateness engaged POST-first-frame: after a decoder stall
  // the sink would otherwise try to render every buffered late frame,
  // producing a burst of stutter and apparent speed-up as it catches up to
  // the audio clock. Device 2026-08-03 13:28:28-13:28:57 saw three separate
  // stall windows (5s, 3s, 7s) with a healthy buffer/network; each recovery
  // was a visible stutter cascade. With a 500ms cap the sink drops any
  // frame more than half a second late instead of racing to render it —
  // recovery becomes: freeze on last good frame, jump forward to current
  // audio-clock position, normal playback resumes cleanly.
  //
  // BUT: engaging the cap at construction breaks preroll. On a fresh
  // pipeline (initial init or post-reconnect), the videosink and the
  // pipeline clock haven't settled into a common running time yet, and
  // 500ms is small enough that arriving buffers can read as "too late"
  // before they've had a chance to be scheduled. The sink then drops every
  // frame, downstream fill stalls, the multiqueue plateaus at ~9s of
  // pending data, `Buffered Until - Position` never crosses the 15s
  // preroll gate, and playback deadlocks. Device log 2026-08-06 11:57:44 →
  // 12:11:58 captured a 14-minute stuck-preroll after a decoder-freeze
  // reconnect on talkSPORT, entirely from this mechanism.
  //
  // Fix: start with max-lateness=-1 (disabled — sink renders every frame
  // regardless of lateness), then flip to 500ms in HandoffHandler on the
  // very first delivered frame. Preroll is unblocked; steady-state stutter
  // cascade bounding still fires as designed once real playback starts.
  //
  // The gold-standard approach is manual pipeline-clock control (stall
  // both audio and video together so there's nothing to catch up to) —
  // see [[gold-standard-playback-roadmap]].
  g_object_set(G_OBJECT(gst_.video_sink), "sync", TRUE, "qos", TRUE,
               "max-lateness", (gint64)(-1),  // disabled during preroll
               NULL);
  g_object_set(G_OBJECT(gst_.video_sink), "signal-handoffs", TRUE, NULL);
  g_signal_connect(G_OBJECT(gst_.video_sink), "handoff",
                   G_CALLBACK(HandoffHandler), this);

  // queue -> v4l2convert -> video/x-raw,format=RGBA,1920x1080 -> fakesink
  //
  // SEAMLESS ABR SWITCHING (fix8-ABR): pin the converter's OUTPUT geometry to a
  // FIXED size and let the HW ISP scale whatever the decoder produces up/down
  // to it. This mirrors how phones/TVs/browsers switch renditions without a
  // hitch: the display surface is a constant size and the scaler absorbs the
  // input resolution change.
  //
  // Why the FIXED output prevents the S_FMT crash on down-switch: previously
  // the output caps constrained only the format (RGBA), so the output
  // resolution TRACKED the input. An ABR down-switch (720p->480p) therefore
  // changed the ISP's OUTPUT format mid-stream, forcing a VIDIOC_S_FMT for
  // AB24 @ 854x480 that a V4L2 M2M device rejects while streaming (EINVAL)
  // -> pipeline error -> reconnect churn -> crash. With a fixed output
  // geometry the output S_FMT is programmed ONCE at preroll and never
  // renegotiated; only the ISP's INPUT (capture-side NV12) changes on a
  // switch, which the decoder drives via the standard V4L2 source-change
  // flow. Bonus: HandoffHandler's width_/height_ never change after preroll,
  // so the Flutter pixel buffer is allocated once (no per-switch texture
  // resize). All ladder rungs are 16:9 so upscaling introduces no aspect
  // distortion.
  //
  // Why 1920x1080 and not 1280x720 (task #39, 2026-08-20): the device screen
  // is 1920x1080 anyway (see Device-Info screen size in every session). When
  // the pin was 1280x720, the ISP was a 1x passthrough on the top-rung
  // (1280x720) input — no scale operation, so a stale crop-rectangle from
  // an earlier smaller input geometry carried over on in-place up-switches.
  // Users saw the 720p output as visibly cropped after a big-jump up-switch
  // (e.g. cold-start 240p → 720p, three rungs skipped, each rung's stale
  // crop state accumulated). Session 2026-08-20 12:41:37 reproduced this
  // exactly with a 426x240 → 1280x720 in-place S_FMT.
  //
  // Pinning to 1920x1080 forces the ISP to always be an active scaler,
  // regardless of input rendition. Every in-place S_FMT triggers a real
  // scale operation, which resets the crop-rectangle to full input
  // dimensions. Also avoids a downstream compositor scale from 720 to
  // 1080 — one scale total instead of two.
  //
  // NOTE (verify on build host): the Pi's v4l2convert is a hardware scaler.
  // Upscale to 1080p is essentially free. If a future build's HW convert
  // cannot scale to 1080p, this filtered link will fail negotiation and
  // Init() returns false -> would then need a HW-scale-capable element or
  // an SW videoscale.
  gst_bin_add_many(GST_BIN(gst_.output), video_queue, gst_.video_convert,
                   gst_.video_sink, NULL);
  if (!gst_element_link(video_queue, gst_.video_convert)) {
    std::cerr << "Failed to link queue to videoconvert" << std::endl;
    return false;
  }
  auto* caps =
      gst_caps_from_string("video/x-raw,format=RGBA,width=1920,height=1080");
  auto link_ok =
      gst_element_link_filtered(gst_.video_convert, gst_.video_sink, caps);
  gst_caps_unref(caps);
  if (!link_ok) {
    std::cerr << "Failed to link videoconvert to fakesink" << std::endl;
    return false;
  }

  // Diagnostic (fix8-ABR): watch the caps on both sides of the ISP so a device
  // run reveals exactly what it negotiates across a 480<->720 rendition switch
  // (see IspCapsLogProbe). Cheap — fires only on a caps change, not per frame.
  if (auto* isp_sink = gst_element_get_static_pad(gst_.video_convert, "sink")) {
    gst_pad_add_probe(isp_sink, GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM,
                      IspCapsLogProbe, (gpointer) "convert-sink", NULL);
    gst_object_unref(isp_sink);
  }
  if (auto* isp_src = gst_element_get_static_pad(gst_.video_convert, "src")) {
    gst_pad_add_probe(isp_src, GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM,
                      IspCapsLogProbe, (gpointer) "convert-src", NULL);
    gst_object_unref(isp_src);
  }

  auto* sinkpad = gst_element_get_static_pad(video_queue, "sink");
  auto* ghost_sinkpad = gst_ghost_pad_new("sink", sinkpad);
  gst_pad_set_active(ghost_sinkpad, TRUE);
  gst_element_add_pad(gst_.output, ghost_sinkpad);
  gst_object_unref(sinkpad);

  const double initial_buffer_target =
      is_live_ ? kBufferTargetSecs : kVodInitialBufferTargetSecs;
  buffer_target_secs_.store(initial_buffer_target);
  vod_buffer_ramp_stage_ = 0;

  g_object_set(gst_.playbin, "uri", uri_.c_str(), NULL);
  g_object_set(gst_.playbin, "video-sink", gst_.output, NULL);

  const gint GST_PLAY_FLAG_VIDEO = 0x00000001;
  const gint GST_PLAY_FLAG_AUDIO = 0x00000002;
  const gint GST_PLAY_FLAG_TEXT = 0x00000004;
  const gint GST_PLAY_FLAG_NATIVE_VIDEO = 0x00000800;
  const gint GST_PLAY_FLAG_BUFFERING = 0x00000080;

  gint flags = GST_PLAY_FLAG_VIDEO | GST_PLAY_FLAG_AUDIO |
               GST_PLAY_FLAG_NATIVE_VIDEO | GST_PLAY_FLAG_BUFFERING;
  flags &= ~GST_PLAY_FLAG_TEXT;
  g_object_set(gst_.playbin, "flags", flags, NULL);

  // The origin emits 10 s HLS segments, so keep roughly three segments of
  // time-depth. This gives the player enough cushion for a late segment fetch.
  //
  // Fixed-rung playback preserves its configured cap. Adaptive VOD starts on
  // the lowest rendition and holds it while the initial buffer grows; it then
  // uses measured segment throughput to select quality. Live video is served
  // through Zerorate's proxy, so its existing startup policy remains intact.
  const bool start_vod_at_lowest = !is_live_ && abr_switching_enabled_;
  guint64 cold_start_kbps = start_vod_at_lowest
                                ? 100
                                : startup_kbps_hint_ > 0
                                      ? startup_kbps_hint_
                                      : kColdStartConnSpeedKbps;
  if (!abr_switching_enabled_) {
    // Pinned: one rendition for the stream's whole life, so the app's
    // startup hint (auth-probe throughput or an old ABR_RESTART rung) can't
    // move it.
    cold_start_kbps = kPinnedConnSpeedKbps;
    std::cout << "STARTUP-RUNG: pinned " << kPinnedConnSpeedKbps << "kbps"
              << (startup_kbps_hint_ > 0
                      ? " (ignoring soatv hint " +
                            std::to_string(startup_kbps_hint_) + "kbps)"
                      : std::string())
              << std::endl;
  } else if (start_vod_at_lowest) {
    std::cout << "STARTUP-RUNG: on-demand starts at the lowest available "
                 "rendition; waiting for measured throughput"
              << std::endl;
  } else if (startup_kbps_hint_ > 0) {
    std::cout << "STARTUP-RUNG: honoring soatv hint " << startup_kbps_hint_
              << "kbps (instead of default " << kColdStartConnSpeedKbps
              << "kbps)" << std::endl;
  }
  startup_conn_kbps_ = cold_start_kbps;
  const gint64 initial_buffer_target_ns = static_cast<gint64>(
      initial_buffer_target * static_cast<double>(GST_SECOND));
  g_object_set(gst_.playbin, "buffer-size", (gint)(10 * 1024 * 1024),
               "buffer-duration", initial_buffer_target_ns,
               "connection-speed", cold_start_kbps, NULL);

  // Audio: audioconvert -> audioresample -> volume -> alsasink
  // (HDMI auto-detected). Explicit alsasink is required because Buildroot
  // omits autoaudiosink. audioresample prevents ALSA sample-rate-mismatch
  // underruns under load. The "volume" element is inserted before the sink
  // so that Init() can mute audio during the preroll gate: playbin's own
  // "mute" property forwards to the audio sink's GstStreamVolume interface,
  // which our alsasink-in-a-bin does not implement (playsink logs
  // "No volume control found / Volume/mute is not available" on start),
  // so driving mute on this element is the only mute path that actually
  // silences audio.
  GstElement* audio_bin = gst_bin_new("audio_bin");
  GstElement* conv = gst_element_factory_make("audioconvert", "audio_convert");
  GstElement* resample =
      gst_element_factory_make("audioresample", "audio_resample");
  GstElement* volume = gst_element_factory_make("volume", "audio_volume");
  GstElement* audio_sink = gst_element_factory_make("alsasink", "audio_alsa");

  if (!audio_bin || !conv || !resample || !volume || !audio_sink) {
    std::cerr << "CreatePipeline: Failed to create audio elements" << std::endl;
  } else {
    std::string audio_device = PickAudioDevice();
    g_object_set(audio_sink, "device", audio_device.c_str(), NULL);
    // ALSA cushion sizing. Previously 50 ms / 100 ms — tight enough on a Pi 4
    // under Flutter render + V4L2 decode + ISP scale + Wi-Fi soft-IRQ load
    // that a ~100 ms scheduling gap caused alsasink underruns, and because
    // the audio sink provides the pipeline clock under sync=TRUE, each
    // underrun hiccuped the clock: video branch either burst-dropped frames
    // to catch up or held frames to wait, showing visible stutter (device
    // log 2026-07-30 15:48:38-15:48:45 showed exactly this — burst deltas
    // of +80/+68/+38/+35/+17 frames in successive wallclock seconds with a
    // full buffer and 5 Mbps throughput). 100 ms / 500 ms is the standard
    // robust default for Pi-class devices; adds ~400 ms audio-branch latency
    // which is imperceptible for live TV (no interactivity beyond channel
    // changes, which rebuild the pipeline anyway).
    g_object_set(audio_sink, "latency-time", (gint64)100000,  // 100 ms
                 "buffer-time", (gint64)500000,               // 500 ms
                 NULL);

    gst_bin_add_many(GST_BIN(audio_bin), conv, resample, volume, audio_sink,
                     NULL);
    if (!gst_element_link(conv, resample) ||
        !gst_element_link(resample, volume) ||
        !gst_element_link(volume, audio_sink)) {
      std::cerr << "CreatePipeline: Failed to link audio chain" << std::endl;
    } else {
      GstPad* apad = gst_element_get_static_pad(conv, "sink");
      GstPad* ghost_apad = gst_ghost_pad_new("sink", apad);
      gst_pad_set_active(ghost_apad, TRUE);
      gst_element_add_pad(audio_bin, ghost_apad);
      gst_object_unref(apad);
      g_object_set(gst_.playbin, "audio-sink", audio_bin, NULL);
      audio_volume_ =
          volume;  // ref held via bin ownership; cleared in DestroyPipeline
      // The audio bin is recreated on pipeline teardown/rebuild. Restore the
      // player-level volume preference on both playbin and the custom volume
      // element instead of silently reverting to GStreamer's 1.0 default.
      g_object_set(gst_.playbin, "volume", volume_, NULL);
      g_object_set(audio_volume_, "volume", volume_, NULL);
    }
  }

  gst_bin_add_many(GST_BIN(gst_.pipeline), gst_.playbin, NULL);

  return true;
}

bool GstVideoPlayer::Preroll() {
  // plughw is exclusive on the box. When another player (the outgoing live
  // mini player, radio/podcast via audioplayers) still holds it, it is usually
  // released within a second or two — wait for it with backoff instead of
  // dropping audio. Only if it stays busy, fall back to a silent sink so the
  // collision does not kill video playback.
  static constexpr int kAlsaBusyRetryDelaysMs[] = {250, 500, 750, 1000};
  constexpr int kAlsaBusyRetries =
      sizeof(kAlsaBusyRetryDelaysMs) / sizeof(kAlsaBusyRetryDelaysMs[0]);
  int busy_retries = 0;
  struct PrerollFlag {
    std::atomic<bool>& flag;
    explicit PrerollFlag(std::atomic<bool>& f) : flag(f) { flag.store(true); }
    ~PrerollFlag() { flag.store(false); }
  } preroll_flag(in_preroll_);
  while (true) {
    audio_device_busy_.store(false);
    audio_device_unsupported_.store(false);
    auto result = gst_element_set_state(gst_.pipeline, GST_STATE_PAUSED);
    if (result != GST_STATE_CHANGE_FAILURE && !audio_device_busy_.load()) {
      // NO_PREROLL (live source) and ASYNC are both acceptable — not errors.
      // NO_PREROLL is GStreamer's authoritative "this source is LIVE" signal.
      // The ALSA open usually fails during this wait (playsink opens alsasink
      // from a streaming thread) and the async change then never completes,
      // so wait in short slices and stop as soon as the bus reports busy or an
      // error. A single 5 s wait per attempt made 4 retries cost ~27 s, all of
      // it blocking a dispose() that joins this thread.
      const auto deadline =
          std::chrono::steady_clock::now() + std::chrono::seconds(5);
      while (!audio_device_busy_.load() && !error_notified_.load() &&
             std::chrono::steady_clock::now() < deadline) {
        GstState state;
        if (gst_element_get_state(gst_.pipeline, &state, NULL,
                                  100 * GST_MSECOND) !=
            GST_STATE_CHANGE_ASYNC) {
          break;
        }
      }
    }
    if (audio_device_busy_.load() && error_notified_.load()) {
      // Another error already reached Dart, which is reconnecting. Retrying
      // here would only hold the device while the new player starts, and
      // Init() fails on error_notified_ regardless.
      std::cerr << "Preroll: ALSA device busy after an error was reported; "
                   "not retrying"
                << std::endl;
      return false;
    }
    if (audio_device_busy_.load()) {
      const bool unsupported = audio_device_unsupported_.load();
      if (!audio_disabled_ && !unsupported &&
          busy_retries < kAlsaBusyRetries) {
        const int delay_ms = kAlsaBusyRetryDelaysMs[busy_retries++];
        std::cerr << "Preroll: ALSA device busy; retry " << busy_retries << "/"
                  << kAlsaBusyRetries << " in " << delay_ms << "ms"
                  << std::endl;
        // NULL closes our half-opened alsasink before the next attempt.
        gst_element_set_state(gst_.pipeline, GST_STATE_NULL);
        gst_element_get_state(gst_.pipeline, NULL, NULL, GST_CLOCK_TIME_NONE);
        std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
        continue;
      }
      if (!audio_disabled_ && DisableAudioSink()) {
        if (unsupported) {
          std::cerr << "Preroll: HDMI audio not supported by the attached "
                       "display (ENOTSUPP); continuing video without audio"
                    << std::endl;
        } else {
          std::cerr << "Preroll: ALSA device still busy after "
                    << busy_retries
                    << " retries; continuing video without audio" << std::endl;
        }
        continue;
      }
      return false;
    }
    if (result == GST_STATE_CHANGE_FAILURE) {
      std::cerr << "Preroll: Failed to change state to PAUSED" << std::endl;
      return false;
    }
    if (busy_retries > 0) {
      std::cout << "Preroll: ALSA device opened after " << busy_retries
                << " retries" << std::endl;
    }

    if (result == GST_STATE_CHANGE_NO_PREROLL && !stream_type_is_explicit_) {
      is_live_ = true;
      std::cout
          << "PREROLL: live source (NO_PREROLL) — EOS will not complete/seek"
          << std::endl;
    } else if (result == GST_STATE_CHANGE_NO_PREROLL && !is_live_) {
      std::cout << "PREROLL: NO_PREROLL ignored because stream type is explicitly "
                   "onDemand"
                << std::endl;
    }
    return true;
  }
}

bool GstVideoPlayer::DisableAudioSink() {
  if (!gst_.pipeline || !gst_.playbin || audio_disabled_) return false;

  // Wait for alsasink to release its file descriptor before replacing it.
  gst_element_set_state(gst_.pipeline, GST_STATE_NULL);
  gst_element_get_state(gst_.pipeline, NULL, NULL, GST_CLOCK_TIME_NONE);

  GstElement* silent_sink =
      gst_element_factory_make("fakesink", "audio_disabled");
  if (!silent_sink) {
    std::cerr << "Preroll: failed to create silent audio fallback" << std::endl;
    return false;
  }
  g_object_set(silent_sink, "sync", FALSE, "async", FALSE, NULL);
  g_object_set(gst_.playbin, "audio-sink", silent_sink, NULL);
  gst_object_unref(silent_sink);
  audio_volume_ = nullptr;
  audio_disabled_ = true;
  audio_device_busy_.store(false);
  return true;
}

void GstVideoPlayer::ReleasePipeline() {
  std::cout << "DISPOSE: releasing pipeline (audio device, decoder)"
            << std::endl;
  DestroyPipeline();
}

void GstVideoPlayer::DestroyPipeline() {
  // Aborts the process if anything below hangs: the watchdog/ABR thread
  // joins, the NULL transition, or the final unref (see TeardownStallGuard).
  TeardownStallGuard stall_guard;

  // From here until the sync handler is detached below, HandleGstMessage()
  // drops every message without touching the pipeline or Flutter.
  tearing_down_.store(true);
  play_state_requested_.store(false);
  StopWatchdog();
  StopAbrEngine();

  if (gst_.video_sink) {
    g_object_set(G_OBJECT(gst_.video_sink), "signal-handoffs", FALSE, NULL);
  }

  // Release the held frame BEFORE the NULL transition. The buffer belongs to
  // v4l2convert's CMA-backed pool; a pool with an outstanding buffer cannot
  // be deactivated and is orphaned, leaking its V4L2/CMA memory. Repeated
  // reconnect cycles then exhaust CMA ("Failed to allocate required memory",
  // "export failed") and every new pipeline renders a blank screen.
  {
    std::lock_guard<std::shared_mutex> lock(mutex_buffer_);
    if (gst_.buffer) {
      gst_buffer_unref(gst_.buffer);
      gst_.buffer = nullptr;
    }
  }

  if (gst_.pipeline) {
    if (!SetPipelineNull(gst_.pipeline, "first") &&
        !RecoverPipelineToNull(gst_.pipeline)) {
      // Unreffing a pipeline whose streaming threads still run deadlocks on
      // a pad stream lock, and keeping it lets those threads call into this
      // object after it is gone. Last resort: restart.
      std::cerr << "TEARDOWN-FAILED: pipeline did not reach NULL even after "
                   "flushing; aborting so the launcher restarts SOATV"
                << std::endl;
      std::abort();
    }
  }

  // A handoff in flight between disabling signal-handoffs and the NULL
  // transition may have stored one more frame — release it as well.
  {
    std::lock_guard<std::shared_mutex> lock(mutex_buffer_);
    if (gst_.buffer) {
      gst_buffer_unref(gst_.buffer);
      gst_.buffer = nullptr;
    }
  }

  if (gst_.bus) {
    gst_bus_set_sync_handler(gst_.bus, NULL, NULL, NULL);
    gst_object_unref(gst_.bus);
    gst_.bus = nullptr;
  }

  if (gst_.pipeline) {
    gst_object_unref(gst_.pipeline);
    gst_.pipeline = nullptr;
  }

  gst_.playbin = nullptr;
  gst_.output = nullptr;
  gst_.video_sink = nullptr;
  gst_.video_convert = nullptr;
  audio_volume_ = nullptr;

  {
    std::lock_guard<std::mutex> lock(abr_mutex_);
    if (hls_demux_) {
      gst_object_unref(hls_demux_);
      hls_demux_ = nullptr;
    }
  }

  last_known_duration_ms_.store(-1);
  // The old bus is detached; a pipeline built after this (restart paths call
  // DestroyPipeline() then create a new one) gets a working handler again.
  tearing_down_.store(false);
}

std::string GstVideoPlayer::ParseUri(const std::string& uri) {
  if (gst_uri_is_valid(uri.c_str())) {
    return uri;
  }

  auto* filename_uri = gst_filename_to_uri(uri.c_str(), NULL);
  if (!filename_uri) {
    std::cerr << "Faild to open " << uri.c_str() << std::endl;
    return uri;
  }
  std::string result_uri(filename_uri);
  g_free(filename_uri);

  return result_uri;
}

void GstVideoPlayer::GetVideoSize(int32_t& width, int32_t& height) {
  if (!gst_.pipeline || !gst_.video_sink) {
    std::cerr
        << "Failed to get video size. The pileline hasn't initialized yet.";
    return;
  }

  auto* sink_pad = gst_element_get_static_pad(gst_.video_sink, "sink");
  if (!sink_pad) {
    std::cerr << "Failed to get a pad";
    return;
  }

  auto* caps = gst_pad_get_current_caps(sink_pad);
  if (!caps) {
    std::cerr << "Failed to get caps" << std::endl;
    gst_object_unref(sink_pad);
    return;
  }

  auto* structure = gst_caps_get_structure(caps, 0);
  if (!structure) {
    std::cerr << "Failed to get a structure" << std::endl;
    gst_caps_unref(caps);
    gst_object_unref(sink_pad);
    return;
  }

  gst_structure_get_int(structure, "width", &width);
  gst_structure_get_int(structure, "height", &height);

#ifdef USE_EGL_IMAGE_DMABUF
  gboolean res = gst_video_info_from_caps(&gst_video_info_, caps);
  if (!res) {
    std::cerr << "Failed to get a gst_video_info" << std::endl;
    gst_caps_unref(caps);
    gst_object_unref(sink_pad);
    return;
  }
#endif  // USE_EGL_IMAGE_DMABUF

  gst_caps_unref(caps);
  gst_object_unref(sink_pad);
}

// static
void GstVideoPlayer::HandoffHandler(GstElement* fakesink, GstBuffer* buf,
                                    GstPad* new_pad, gpointer user_data) {
  auto* self = reinterpret_cast<GstVideoPlayer*>(user_data);
  auto* caps = gst_pad_get_current_caps(new_pad);
  auto* structure = gst_caps_get_structure(caps, 0);

  int width = 0, height = 0;
  gst_structure_get_int(structure, "width", &width);
  gst_structure_get_int(structure, "height", &height);
  gst_caps_unref(caps);

  // Keep the exclusive section to a pointer swap. Every moment it is held is
  // a window in which GetFrameBuffer()'s try_lock fails (frame_lock_busy);
  // unreffing the previous frame in here (returning it to v4l2convert's pool,
  // ~0.2 ms avg and up to 6 ms measured on the Pi) was ~99% of that window.
  // Unreffing after unlock is safe: GetFrameBuffer() only reads gst_.buffer
  // under the lock, so once it is swapped no copy can still reach the old one.
  // DestroyPipeline()'s NULL transition waits for this handler to return, so
  // the old frame still goes back to its pool before the pool is deactivated.
  //
  // TEXTURE_DIAG only: time the wait, the exclusive section and the unref.
  const bool timed = self->frame_diag_enabled_.load(std::memory_order_relaxed);
  std::chrono::steady_clock::time_point wait_started, locked_at, unlocking_at,
      unref_done;
  if (timed) wait_started = std::chrono::steady_clock::now();
  GstBuffer* previous = nullptr;
  {
    std::lock_guard<std::shared_mutex> lock(self->mutex_buffer_);
    if (timed) locked_at = std::chrono::steady_clock::now();
    self->width_ = width;
    self->height_ = height;
    previous = self->gst_.buffer;
    self->gst_.buffer = gst_buffer_ref(buf);
    if (timed) unlocking_at = std::chrono::steady_clock::now();
  }
  if (previous) gst_buffer_unref(previous);
  if (timed) unref_done = std::chrono::steady_clock::now();
  if (timed) {
    auto ns = [](std::chrono::steady_clock::duration d) {
      return static_cast<uint64_t>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(d).count());
    };
    // Single writer (the streaming thread); the TEXTURE_DIAG thread only
    // exchanges these to 0, so a racing reset can at worst drop one sample.
    auto record_max = [](std::atomic<uint64_t>& maximum, uint64_t value) {
      if (value > maximum.load(std::memory_order_relaxed))
        maximum.store(value, std::memory_order_relaxed);
    };
    const uint64_t wait_ns = ns(locked_at - wait_started);
    const uint64_t hold_ns = ns(unlocking_at - locked_at);
    const uint64_t unref_ns = ns(unref_done - unlocking_at);
    self->handoff_lock_samples_.fetch_add(1, std::memory_order_relaxed);
    self->handoff_wait_ns_.fetch_add(wait_ns, std::memory_order_relaxed);
    self->handoff_hold_ns_.fetch_add(hold_ns, std::memory_order_relaxed);
    self->handoff_unref_ns_.fetch_add(unref_ns, std::memory_order_relaxed);
    record_max(self->handoff_wait_max_ns_, wait_ns);
    record_max(self->handoff_hold_max_ns_, hold_ns);
    record_max(self->handoff_unref_max_ns_, unref_ns);
  }

  // Wake Init()'s condition variable on the very first frame. Also engage
  // the video sink's max-lateness cap NOW that preroll is proven complete —
  // it starts at -1 (disabled) so preroll can never be blocked by a
  // frame-drop cascade, and flips to 500 ms here so subsequent decoder
  // stalls in steady-state are still bounded per the original 0c891c3
  // rationale. See CreatePipeline() comment for the full story.
  if (!self->first_frame_ready_.exchange(true)) {
    self->LogPlaybackStartup(
        "first_frame",
        "width=" + std::to_string(width) + " height=" + std::to_string(height));
    if (self->gst_.video_sink) {
      g_object_set(G_OBJECT(self->gst_.video_sink), "max-lateness",
                   (gint64)(500 * GST_MSECOND), NULL);
      std::cout << "MAX-LATENESS: engaged 500ms after first-frame delivery"
                << std::endl;
    }
    self->first_frame_cv_.notify_all();
  }

  // Deferred-init path: only fires if Init() timed out before this frame
  // arrived and left initialized_ = false. In the normal case Init() wins
  // the exchange and calls OnNotifyInitialized() itself.
  if (!self->initialized_.exchange(true)) {
    self->stream_handler_->OnNotifyInitialized();
    self->stream_handler_->OnNotifyPlaying(true);
    // Init()'s post-preroll unmute is gated on first_frame_ready_ so audio
    // stays muted through the preroll wait. On the deferred-init path Init()
    // returned before this frame arrived, so we must unmute here or audio
    // stays silent for the rest of the session.
    if (self->audio_volume_) {
      g_object_set(self->audio_volume_, "mute", self->mute_ ? TRUE : FALSE,
                   NULL);
    }
  }

  // Ground-truth liveness signal for the watchdog: only moves when a real
  // video buffer reaches the sink, so a wedged decoder stalls it.
  self->frames_handed_off_.fetch_add(1, std::memory_order_relaxed);
  if (self->seek_in_progress_.exchange(false)) {
    self->last_seek_started_ticks_.store(0);
    std::cout << "SEEK: first decoded frame reached sink" << std::endl;
  }

  self->stream_handler_->OnNotifyFrameDecoded();
}

void GstVideoPlayer::LogPlaybackHealth(
    GstState state, uint64_t frames, std::chrono::steady_clock::time_point now,
    std::chrono::steady_clock::time_point last_frame_time) {
  if (!gst_.pipeline) return;

  // Example:
  // Current Position: 120 sec
  // Buffered Until: 140 sec
  // Buffer Health: 20 sec
  // Network Throughput: 3500 kbps
  // Actual measured throughput: throughput = segment_size_bytes /
  // download_time_seconds

  gint64 position = 0;
  const bool has_position =
      gst_element_query_position(gst_.pipeline, GST_FORMAT_TIME, &position);
  const double position_secs =
      has_position
          ? static_cast<double>(position) / static_cast<double>(GST_SECOND)
          : -1.0;

  const int pct = last_buffering_percent_.load();
  double buffered_until_secs = -1.0;
  double buffer_health_secs = -1.0;
  bool used_estimate = true;

  GstQuery* query = gst_query_new_buffering(GST_FORMAT_TIME);
  if (query && gst_element_query(gst_.pipeline, query)) {
    GstFormat format = GST_FORMAT_TIME;
    gint64 start = 0;
    gint64 stop = -1;
    gint64 estimated_total = -1;
    gst_query_parse_buffering_range(query, &format, &start, &stop,
                                    &estimated_total);
    if (format == GST_FORMAT_TIME && has_position && stop >= position) {
      buffered_until_secs =
          static_cast<double>(stop) / static_cast<double>(GST_SECOND);
      buffer_health_secs = static_cast<double>(stop - position) /
                           static_cast<double>(GST_SECOND);
      used_estimate = false;
    }
  }
  if (query) gst_query_unref(query);

  if (used_estimate && has_position && pct >= 0) {
    buffer_health_secs = (static_cast<double>(pct) / 100.0) *
                         buffer_target_secs_.load();
    buffered_until_secs = position_secs + buffer_health_secs;
  }

  guint64 last_segment_bytes = 0;
  double last_segment_secs = 0.0;
  double last_segment_bps = 0.0;
  {
    std::lock_guard<std::mutex> lock(abr_mutex_);
    last_segment_bytes = last_segment_bytes_;
    last_segment_secs = last_segment_download_secs_;
    last_segment_bps = last_segment_throughput_bps_;
  }

  const auto no_frame_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(now -
                                                            last_frame_time)
          .count();

  stream_handler_->OnNotifyPlaybackDiagnostics(
      buffer_health_secs, used_estimate, static_cast<int64_t>(frames),
      no_frame_ms, state == GST_STATE_PLAYING);

  std::cout << "HEALTH: state=" << gst_element_state_get_name(state)
            << " Current Position: ";
  if (has_position) {
    std::cout << static_cast<int>(position_secs) << " sec";
  } else {
    std::cout << "unknown";
  }

  std::cout << " Buffered Until: ";
  if (buffered_until_secs >= 0.0) {
    std::cout << static_cast<int>(buffered_until_secs) << " sec";
  } else {
    std::cout << "unknown";
  }

  std::cout << " Buffer Health: ";
  if (buffer_health_secs >= 0.0) {
    std::cout << static_cast<int>(buffer_health_secs) << " sec";
    if (used_estimate) std::cout << " (est)";
  } else {
    std::cout << "unknown";
  }

  std::cout << " Buffer Percent: ";
  if (pct >= 0) {
    std::cout << pct << "%";
  } else {
    std::cout << "unknown";
  }

  std::cout << " Target Buffer: "
            << static_cast<int>(buffer_target_secs_.load())
            << " sec Frames: " << frames << " No Frame For: " << no_frame_ms
            << " ms";

  if (last_segment_bytes > 0 && last_segment_secs > 0.0) {
    std::cout << " Network Throughput: "
              << static_cast<int>(last_segment_bps / 1000.0) << " kbps"
              << " (segment=" << last_segment_bytes << "B/" << last_segment_secs
              << "s)";
  } else {
    std::cout << " Network Throughput: unknown";
  }

  std::cout << std::endl;

  // Buffer-collapse detector. On device 2026-08-03 14:14:04, buffer_health
  // dropped from 30s to 2s inside a single tick with no ABR decision, no
  // rendition switch, no bus error — and playback never recovered for the
  // next ~7 minutes. We do not know what triggered it. Emit a prominent log
  // line whenever we see the same shape (drop >=5s in one tick) so the next
  // occurrence carries context to diagnose the cause.
  //
  // Passive: no behavior change. Just captures hlsdemux + multiqueue state
  // at the moment of collapse. Future work adds bus-message capture for
  // FLUSH_START / SEGMENT_START / hlsdemux ELEMENT messages.
  if (prev_buffer_health_secs_ >= 0.0 && buffer_health_secs >= 0.0 &&
      prev_buffer_health_secs_ - buffer_health_secs >= 5.0) {
    // The delta itself is worth flagging even without more state.
    std::cout << "BUFFER-COLLAPSE: dropped from "
              << static_cast<int>(prev_buffer_health_secs_) << "s to "
              << static_cast<int>(buffer_health_secs)
              << "s in one tick; pos=" << static_cast<int>(position_secs)
              << "s pct=" << pct
              << "% state=" << gst_element_state_get_name(state) << std::endl;

    // Stamp for the ABR calm-mode gate (task #46, 2026-08-17). Any up-switch
    // firing within kPostCollapseQuietSecs of this timestamp gets routed
    // through ABR_RESTART instead of in-place SetConnectionSpeedKbps —
    // the recovery-from-collapse window has re-plugging inputselectors
    // and in-place variant switches during that window crashed the app.
    last_buffer_collapse_ns_.store(
        std::chrono::steady_clock::now().time_since_epoch().count(),
        std::memory_order_relaxed);

    // Dump hlsdemux's current-bitrate — if it changed at the moment of the
    // drop, a manifest refresh / rendition selection is likely the trigger.
    GstElement* demux = nullptr;
    {
      std::lock_guard<std::mutex> lock(abr_mutex_);
      if (hls_demux_) demux = GST_ELEMENT(gst_object_ref(hls_demux_));
    }
    if (demux) {
      for (const char* prop : {"current-bitrate", "current-bandwidth"}) {
        double value = 0.0;
        if (GetNumericProperty(demux, prop, &value)) {
          std::cout << "BUFFER-COLLAPSE: hlsdemux " << prop << "="
                    << static_cast<guint64>(value) << std::endl;
        }
      }
      gst_object_unref(demux);
    }

    // Dump the ring of recent bus messages. The event that caused the flush
    // is almost certainly in the last few — SEGMENT_START, STREAM_START, an
    // ELEMENT message from hlsdemux, or similar. Device 2026-08-03 16:43:05
    // captured the collapse with no context; this makes the next occurrence
    // self-explanatory.
    DumpBusMsgRing();
  }
  prev_buffer_health_secs_ = buffer_health_secs;
}

void GstVideoPlayer::PushBusMsgRing(const std::string& type,
                                    const std::string& src_name,
                                    const std::string& extra) {
  std::lock_guard<std::mutex> lock(bus_msg_ring_mutex_);
  bus_msg_ring_.push_back(
      {std::chrono::steady_clock::now(), type, src_name, extra});
  // Cap at 20 — enough to see the immediate lead-up to a collapse, small
  // enough that the dump is readable and the streaming-thread mutex stays fast.
  while (bus_msg_ring_.size() > 20) {
    bus_msg_ring_.pop_front();
  }
}

void GstVideoPlayer::DumpBusMsgRing() {
  std::deque<BusMsgEntry> snapshot;
  {
    std::lock_guard<std::mutex> lock(bus_msg_ring_mutex_);
    snapshot = bus_msg_ring_;
  }
  if (snapshot.empty()) {
    std::cout << "BUS-RING: (empty)" << std::endl;
    return;
  }
  const auto now = std::chrono::steady_clock::now();
  std::cout << "BUS-RING: last " << snapshot.size()
            << " bus messages (most recent first):" << std::endl;
  // Print newest-first so the collapse trigger is on the first line.
  for (auto it = snapshot.rbegin(); it != snapshot.rend(); ++it) {
    const auto age_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(now - it->when)
            .count();
    std::cout << "BUS-RING:   -" << age_ms << "ms " << it->type
              << " src=" << it->src_name;
    if (!it->extra.empty()) std::cout << " " << it->extra;
    std::cout << std::endl;
  }
}

bool GstVideoPlayer::TryFlushRecovery() {
  // Called by the watchdog when playback has been stuck for ~8 s but the
  // network and buffer look fine. Cycle PAUSED -> PLAYING to force the
  // pipeline's state machine to tick — this often clears a stuck internal
  // state without requiring a seek.
  //
  // The prior seek-based approach (74ad4f9) returned false on device
  // 2026-08-03 16:43:20 (`FLUSH-RECOVERY: gst_element_seek failed`), which
  // matches the general expectation that live HLS pipelines don't accept
  // seeks in their default configuration. State-cycle recovery is cheaper
  // and doesn't depend on seekability.
  //
  // Note: an earlier attempt (2026-08-12 706a167) tried sending flush-start
  // + flush-stop(reset_time=TRUE) events on the video sink pad BEFORE this
  // state cycle. Device evidence showed those flush events combined with
  // the state-cycle wedged the pipeline in PAUSED indefinitely — the ASYNC
  // PLAYING transition never completed. Reverted here. If a flush-based
  // recovery is retried in future, it needs to (a) NOT use reset_time=TRUE
  // on live pipelines (it resets running-time to 0 while the source keeps
  // producing at high timestamps, causing all buffers to be dropped as
  // "too late"), and (b) NOT be combined with a state cycle in the same
  // recovery attempt.
  //
  // If the pipeline still doesn't produce frames after this, the watchdog's
  // 10 s escalation to full reconnect catches it — now state-agnostic
  // (see StartWatchdog fatal-timeout branch).
  if (!gst_.pipeline) return false;

  std::cout << "FLUSH-RECOVERY: cycling PAUSED -> PLAYING to unblock stuck "
               "playback"
            << std::endl;

  // Move to PAUSED. If the pipeline was truly stuck, downstream elements will
  // flush their internal state during this transition.
  auto pause_result = gst_element_set_state(gst_.pipeline, GST_STATE_PAUSED);
  if (pause_result == GST_STATE_CHANGE_FAILURE) {
    std::cerr << "FLUSH-RECOVERY: failed to enter PAUSED" << std::endl;
    return false;
  }

  // Immediately request PLAYING again. We don't block waiting for PAUSED to
  // finish transitioning — the state-change to PLAYING will queue after it.
  auto play_result = gst_element_set_state(gst_.pipeline, GST_STATE_PLAYING);
  if (play_result == GST_STATE_CHANGE_FAILURE) {
    std::cerr << "FLUSH-RECOVERY: failed to re-enter PLAYING" << std::endl;
    return false;
  }

  std::cout << "FLUSH-RECOVERY: state cycle posted" << std::endl;
  return true;
}

bool GstVideoPlayer::ShouldStartUnderrunHold(GstState state,
                                             int buffering_percent,
                                             bool has_reached_playing) const {
  if (!underrun_hold_enabled_ || !is_live_ || !adaptive_demux2_.load()) {
    return false;
  }
  if (!has_reached_playing || state != GST_STATE_PLAYING ||
      !play_state_requested_.load() || buffering_percent != 0) {
    return false;
  }
  // Only a fresh "queues empty" transition counts. After a resume the stored
  // percent may still read 0 (e.g. the hold resumed on downloaded segments
  // before hlsdemux2 posted a new percent); re-holding on that stale value
  // would pause again on every tick.
  const int64_t empty_ticks = buffering_empty_ticks_.load();
  return empty_ticks > 0 && empty_ticks > last_underrun_hold_end_ticks_;
}

bool GstVideoPlayer::StartUnderrunHold(
    std::chrono::steady_clock::time_point now) {
  if (!gst_.pipeline) return false;
  ++underrun_hold_count_;
  if (last_underrun_hold_end_ticks_ > 0) {
    const auto last_end = std::chrono::steady_clock::time_point(
        std::chrono::steady_clock::duration(last_underrun_hold_end_ticks_));
    const auto played_secs =
        std::chrono::duration_cast<std::chrono::seconds>(now - last_end)
            .count();
    if (played_secs < kUnderrunRepeatWindowSecs) {
      underrun_hold_level_ =
          std::min(underrun_hold_level_ + 1, kUnderrunMaxLevel);
    } else if (played_secs >= kUnderrunRelaxSecs) {
      underrun_hold_level_ = 0;
    }
  }
  std::cout << "UNDERRUN: hlsdemux2 queues empty — pausing live pipeline "
               "until the stream refills (hold #"
            << underrun_hold_count_ << " level=" << underrun_hold_level_
            << ", resume after at least "
            << kUnderrunMinHoldMsByLevel[underrun_hold_level_] << "ms once "
            << kUnderrunResumePercent << "% or " << kUnderrunResumeSegments
            << " new segments, give up after "
            << kUnderrunMaxHoldSecsByLevel[underrun_hold_level_] << "s)"
            << std::endl;
  // PLAYING -> PAUSED is asynchronous: sinks still holding a buffer preroll
  // immediately, starved ones complete it when data arrives. Either way the
  // clock stops now, so nothing that arrives during the gap is judged late.
  if (gst_element_set_state(gst_.pipeline, GST_STATE_PAUSED) ==
      GST_STATE_CHANGE_FAILURE) {
    std::cerr << "UNDERRUN: failed to enter PAUSED — leaving pipeline playing"
              << std::endl;
    last_underrun_hold_end_ticks_ = now.time_since_epoch().count();
    return false;
  }
  underrun_hold_started_ = now;
  underrun_hold_segments_at_start_ =
      demux2_segments_completed_.load(std::memory_order_relaxed);
  underrun_hold_active_.store(true);
  // Tell Dart the live stream is buffering (not paused), so the app shows a
  // buffering state and never sees an unsolicited pause to auto-resume.
  stream_handler_->OnNotifyBufferingStart();
  return true;
}

void GstVideoPlayer::EndUnderrunHold(std::chrono::steady_clock::time_point now,
                                     const char* reason, bool resume_playing) {
  underrun_hold_active_.store(false);
  last_underrun_hold_end_ticks_ = now.time_since_epoch().count();
  const auto held_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                           now - underrun_hold_started_)
                           .count();
  bool resumed = false;
  if (resume_playing && gst_.pipeline) {
    resumed = gst_element_set_state(gst_.pipeline, GST_STATE_PLAYING) !=
              GST_STATE_CHANGE_FAILURE;
    if (!resumed) {
      std::cerr << "UNDERRUN: failed to re-enter PLAYING — the frozen-playback "
                   "watchdog will rebuild if frames do not resume"
                << std::endl;
    }
  }
  std::cout << "UNDERRUN: hold #" << underrun_hold_count_ << " ended after "
            << held_ms << "ms reason=" << reason
            << " resumed=" << (resumed ? "true" : "false")
            << " buffer_percent=" << last_buffering_percent_.load()
            << std::endl;
  // Only a real resume ends the buffering state for Dart. On a refill timeout
  // the error that follows drives recovery, and soatv treats bufferingEnd as
  // proof of a productive stream (it resets its reconnect budget).
  if (resumed) stream_handler_->OnNotifyBufferingEnd();
}

void GstVideoPlayer::StartWatchdog() {
  if (watchdog_running_.exchange(true)) return;  // already running
  {
    std::lock_guard<std::mutex> lock(watchdog_mutex_);
    last_buffering_progress_time_ = std::chrono::steady_clock::now();
  }
  watchdog_thread_ = std::thread([this]() {
    constexpr auto kCheckInterval = std::chrono::seconds(1);
    // 10 s (down from 30 s): silent reconnect UX holds the last frame while
    // the Dart side spins up a replacement player, so a shorter freeze window
    // is invisible to the user and cuts recovery latency by 20 s. Empirically
    // the intermediate flush-recovery at 8 s has never resumed frames on
    // device (device logs 2026-08-03), so there is no benefit to waiting past
    // the flush-recovery window before triggering the full reconnect.
    constexpr int kFrameStallTimeoutSecs =
        10;  // PLAYING but no frame this long

    // Frame-arrival baseline. Locals: touched only by this thread.
    uint64_t last_seen_frames =
        frames_handed_off_.load(std::memory_order_relaxed);
    auto last_frame_advance_time = std::chrono::steady_clock::now();
    // Set once the pipeline reaches PLAYING at least once. Gates the state-
    // agnostic wedge escalation below — during initial preroll the pipeline
    // is legitimately in PAUSED for many seconds, so we only start escalating
    // on non-PLAYING wedges AFTER we've seen a successful PLAYING transition.
    bool has_reached_playing = false;

    while (true) {
      std::chrono::steady_clock::time_point progress_snap;
      {
        std::unique_lock<std::mutex> lock(watchdog_mutex_);
        watchdog_cv_.wait_for(lock, kCheckInterval);
        if (!watchdog_running_.load()) break;
        progress_snap = last_buffering_progress_time_;
      }

      auto now = std::chrono::steady_clock::now();
      const int pct = last_buffering_percent_.load();

      // A flushing HLS seek legitimately stops decoded frames while the demuxer
      // opens a distant segment and refills its queues. Never run the generic
      // state-cycle recovery or fatal reconnect inside this bounded grace
      // period; both can collide with the in-flight flush and wedge V4L2.
      constexpr auto kSeekGrace = std::chrono::seconds(15);
      const int64_t seek_started_ticks = last_seek_started_ticks_.load();
      if (seek_in_progress_.load() && seek_started_ticks > 0) {
        const auto seek_started = std::chrono::steady_clock::time_point(
            std::chrono::steady_clock::duration(seek_started_ticks));
        if (now - seek_started < kSeekGrace) {
          last_seen_frames =
              frames_handed_off_.load(std::memory_order_relaxed);
          last_frame_advance_time = now;
          continue;
        }
      }

      // --- Check 1 (DIAGNOSTIC ONLY — no longer reconnects): buffer-% plateau.
      // A LIVE stream sitting at the live edge legitimately plateaus below
      // 100%: the cache-target (e.g. 30s) is unsatisfiable because no segments
      // beyond the live edge exist yet, so buffering messages just stop at ~91%
      // with no % change. That is NOT a stall while frames keep arriving.
      // Firing a full re-init here tore down healthy streams — device log
      // 2026-06-22 showed 7 reconnects, ALL buffer-% fires at 91-96%, with ZERO
      // frame-arrival stalls (grep -c "no video frame" = 0). Genuine starvation
      // that actually freezes playback is caught by the frame-arrival check
      // below (Check 2), which is the ground truth. So: log and FALL THROUGH —
      // do not break, do not re-baseline Check 2 (a live-edge plateau keeps the
      // pipeline PLAYING and frames flowing, so Check 2 stays silent on its
      // own). ---
      if (pct >= 0 && pct < 100 && play_state_requested_.load()) {
        auto stalled_secs = std::chrono::duration_cast<std::chrono::seconds>(
                                now - progress_snap)
                                .count();
        if (stalled_secs >= kFrameStallTimeoutSecs) {
          std::cout << "WATCHDOG: buffer=" << pct << "% no %-change for "
                    << stalled_secs
                    << "s (diagnostic; not fatal — frame-arrival "
                       "governs reconnect)"
                    << std::endl;
        }
      }

      // --- Check 2: Playback frozen (pipeline is PLAYING but no video frame
      // advances) ---
      if (!gst_.pipeline) continue;  // safe: StopWatchdog joins before teardown
      GstState state = GST_STATE_VOID_PENDING;
      gst_element_get_state(gst_.pipeline, &state, nullptr, 0);
      uint64_t frames = frames_handed_off_.load(std::memory_order_relaxed);

      // --- Live underrun hold: runs before the frozen/wedged checks, which
      // must not count a deliberate pause as a stall. ---
      if (underrun_hold_active_.load()) {
        const auto held_secs = std::chrono::duration_cast<std::chrono::seconds>(
                                   now - underrun_hold_started_)
                                   .count();
        const uint64_t new_segments =
            demux2_segments_completed_.load(std::memory_order_relaxed) -
            underrun_hold_segments_at_start_;
        const auto held_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(
                now - underrun_hold_started_)
                .count();
        const bool min_hold_served =
            held_ms >= kUnderrunMinHoldMsByLevel[underrun_hold_level_];
        if (!play_state_requested_.load()) {
          EndUnderrunHold(now, "playback-no-longer-requested",
                          /*resume_playing=*/false);
        } else if (min_hold_served &&
                   (pct >= kUnderrunResumePercent ||
                    new_segments >= kUnderrunResumeSegments)) {
          EndUnderrunHold(now,
                          pct >= kUnderrunResumePercent ? "buffer-refilled"
                                                        : "new-segments",
                          /*resume_playing=*/true);
        } else if (held_secs >=
                   kUnderrunMaxHoldSecsByLevel[underrun_hold_level_]) {
          std::string msg =
              "Playback frozen: live stream did not refill within " +
              std::to_string(held_secs) + "s of an underrun";
          std::cout << "WATCHDOG: " << msg << " — notifying Flutter to re-init"
                    << std::endl;
          EndUnderrunHold(now, "refill-timeout", /*resume_playing=*/false);
          DumpKernelFreezeDiagnostic();
          watchdog_running_.store(false);
          // Same unconditional emit as the frozen-playback branch below.
          last_error_ = msg;
          stream_handler_->OnNotifyError(msg);
          error_notified_.store(true);
          abr_running_.store(false);
          abr_cv_.notify_all();
          break;
        }
        // Holding or just resumed: either way the stall clock restarts here,
        // so the frozen check measures only time spent actually playing.
        last_seen_frames = frames;
        last_frame_advance_time = now;
        LogPlaybackHealth(state, frames, now, last_frame_advance_time);
        continue;
      }
      if (ShouldStartUnderrunHold(state, pct, has_reached_playing)) {
        if (StartUnderrunHold(now)) {
          last_seen_frames = frames;
          last_frame_advance_time = now;
          LogPlaybackHealth(state, frames, now, last_frame_advance_time);
          continue;
        }
      }

      if (state != GST_STATE_PLAYING) {
        // Re-baseline the frame-arrival counter unless we've previously
        // reached PLAYING AND playback is currently requested. This is
        // the state-agnostic wedge escalation: if we've been playing
        // successfully before, and the user hasn't paused, but state has
        // fallen back to something other than PLAYING for the full
        // timeout, the pipeline is wedged and must reconnect. Two
        // observed wedge classes this covers:
        //   - SoftRecover state-cycle stuck in PAUSED forever (device
        //     log 2026-08-12 16:44).
        //   - Stuck-init when Play() returned ASYNC and state stayed
        //     READY (task #42, 2026-08-12 14:23). Note: THIS class isn't
        //     covered by has_reached_playing — we've never been PLAYING
        //     in that case. Task #42 stays open for that scenario.
        // Legitimate reasons state isn't PLAYING that must NOT escalate:
        //   - Initial preroll (haven't reached PLAYING yet)
        //   - User-requested pause (play_state_requested_ == false)
        if (has_reached_playing && play_state_requested_.load()) {
          LogPlaybackHealth(state, frames, now, last_frame_advance_time);
          auto wedged_secs = std::chrono::duration_cast<std::chrono::seconds>(
                                 now - last_frame_advance_time)
                                 .count();
          if (wedged_secs >= kFrameStallTimeoutSecs) {
            std::string msg = "Playback wedged: play requested but state=" +
                              std::string(gst_element_state_get_name(state)) +
                              " for " + std::to_string(wedged_secs) + "s";
            std::cout << "WATCHDOG: " << msg
                      << " — notifying Flutter to re-init" << std::endl;
            DumpKernelFreezeDiagnostic();
            watchdog_running_.store(false);
            // Emit unconditionally (task #61) — see the "Playback frozen"
            // branch below for full rationale. A watchdog fatal must always
            // reach soatv even if an earlier soft-error already flipped
            // error_notified_.
            last_error_ = msg;
            stream_handler_->OnNotifyError(msg);
            error_notified_.store(true);
            abr_running_.store(false);
            abr_cv_.notify_all();
            break;
          }
          continue;
        }
        // Legitimate non-PLAYING (initial preroll or user pause) — baseline.
        last_seen_frames = frames;
        last_frame_advance_time = now;
        LogPlaybackHealth(state, frames, now, last_frame_advance_time);
        continue;
      }
      // We've observed state=PLAYING at least once.
      has_reached_playing = true;

      if (frames != last_seen_frames) {
        last_seen_frames = frames;
        last_frame_advance_time = now;
        LogPlaybackHealth(state, frames, now, last_frame_advance_time);
        continue;
      }

      LogPlaybackHealth(state, frames, now, last_frame_advance_time);
      auto frozen_secs = std::chrono::duration_cast<std::chrono::seconds>(
                             now - last_frame_advance_time)
                             .count();
      if (frozen_secs > 0) {
        std::cout << "WATCHDOG: PLAYING but no video frame for " << frozen_secs
                  << "s" << std::endl;
      }

      // Intermediate soft-recovery attempt (task #29). At 8 s of no-frame-
      // advance with a healthy network, try to unstick the wedged decoder
      // via TryFlushRecovery() — flush-start/flush-stop events on the video
      // sink pad, followed by a state-cycle nudge. This attempts recovery
      // WITHOUT the full pipeline teardown that OnNotifyError triggers.
      // Every teardown invokes the bcm2835_codec kernel bug that leaks
      // capture buffers; avoiding teardown preserves driver-side accounting.
      // Falls through to the 10 s OnNotifyError path if frames don't
      // resume — same total user-visible timeout as before.
      //
      // Guards:
      // - frozen_secs in [kFlushRecoveryAfterSecs, kFrameStallTimeoutSecs):
      //   only in the middle window, not right after a stall starts.
      // - Recent throughput sample >= kFlushRecoveryHealthyKbps: no point
      //   flushing if there's no data upstream to decode.
      // - >= 30 s since our last flush: don't spam if the first didn't take.
      constexpr int kFlushRecoveryAfterSecs = 8;
      constexpr int kFlushRecoveryCooldownSecs = 30;
      constexpr double kFlushRecoveryHealthyKbps = 1000.0;
      if (frozen_secs >= kFlushRecoveryAfterSecs &&
          frozen_secs < kFrameStallTimeoutSecs) {
        double recent_bps = 0.0;
        {
          std::lock_guard<std::mutex> lock(abr_mutex_);
          recent_bps = last_segment_throughput_bps_;
        }
        const double recent_kbps = recent_bps / 1000.0;
        const bool cooldown_served =
            last_flush_recovery_time_.time_since_epoch().count() == 0 ||
            now - last_flush_recovery_time_ >
                std::chrono::seconds(kFlushRecoveryCooldownSecs);
        if (recent_kbps >= kFlushRecoveryHealthyKbps && cooldown_served) {
          std::cout << "WATCHDOG: attempting flush recovery — frozen_secs="
                    << frozen_secs << " recent_throughput=" << recent_kbps
                    << "kbps" << std::endl;
          last_flush_recovery_time_ = now;
          TryFlushRecovery();
          // Don't reset last_frame_advance_time here — the seek is
          // asynchronous, so HandoffHandler bumping frames_handed_off_ is what
          // will confirm recovery on the next tick. If frames still don't
          // advance, we fall through to the 30 s reconnect path.
        }
      }

      if (frozen_secs >= kFrameStallTimeoutSecs) {
        std::string msg = "Playback frozen: no video frame for " +
                          std::to_string(frozen_secs) + "s while PLAYING";
        std::cout << "WATCHDOG: " << msg << " — notifying Flutter to re-init"
                  << std::endl;
        DumpKernelFreezeDiagnostic();
        watchdog_running_.store(false);
        // Emit unconditionally (task #61). Device log 2026-08-29 01:58 showed a
        // 4-hour zombie state: our ABR fired ABR_RESTART at 01:58:05 (setting
        // error_notified_=true), soatv did not reconnect for reasons unknown,
        // decoder wedged 8s later, and this compare_exchange_strong found the
        // flag already true — OnNotifyError was silently skipped and no
        // recovery path ever fired. A watchdog fatal must always reach soatv;
        // duplicate reconnect events are safely deduped on the Dart side via
        // _reconnectInFlight. Stop the ABR thread too so its heartbeat log
        // spam stops on a dead pipeline.
        last_error_ = msg;
        stream_handler_->OnNotifyError(msg);
        error_notified_.store(true);
        abr_running_.store(false);
        abr_cv_.notify_all();
        break;
      }
    }
  });
}

void GstVideoPlayer::StopWatchdog() {
  watchdog_running_.store(false);
  watchdog_cv_.notify_all();
  if (watchdog_thread_.joinable()) {
    watchdog_thread_.join();
  }
}

// ============================================================
// ABR engine — Continuous Playback Intelligence
//
// Measurement : pad probe on hlsdemux sink counts segment-download bursts
//               (bytes / active transfer time = true network throughput)
// Prediction  : min(fast mean, harmonic mean) with a jitter discount
// Policy      : buffer-health safety zones; down-switch immediately,
//               up-switch only with headroom + dwell time (anti-flap)
// Actuation   : hlsdemux "connection-speed" (kbps) — the demuxer picks the
//               best rendition under that figure at each segment boundary,
//               so switches never interrupt playback
// ============================================================

// static
void GstVideoPlayer::DeepElementAddedHandler(GstBin* /*bin*/,
                                             GstBin* /*sub_bin*/,
                                             GstElement* element,
                                             gpointer user_data) {
  auto* self = reinterpret_cast<GstVideoPlayer*>(user_data);
  gchar* name = gst_element_get_name(element);
  if (name && g_str_has_prefix(name, "hlsdemux")) {
    // Keep a ref for the ABR engine (connection-speed actuation). The
    // throughput probe does NOT go here: hlsdemux's sink pad only carries the
    // periodic manifest/playlist (a few KB) — the media segments are fetched by
    // the demux's internal source and never cross this pad, so a probe here
    // never measures a real segment (throughput read as "unknown").
    {
      std::lock_guard<std::mutex> lock(self->abr_mutex_);
      if (self->hls_demux_) gst_object_unref(self->hls_demux_);
      self->hls_demux_ = GST_ELEMENT(gst_object_ref(element));
    }
    std::cout << "ABR: found hlsdemux element: " << name << std::endl;
    if (!self->hls_demux_ready_logged_.exchange(true)) {
      self->LogPlaybackStartup("hls_demux_ready");
    }
    // Task #50 (2026-08-22): remove hlsdemux's default 0.8 safety multiplier
    // on connection-speed. hlsdemux picks the highest rendition whose bandwidth
    // is <= connection-speed * bitrate-limit. With the default 0.8, our
    // published connection-speed (already safety-shaved by AbrTick's 0.85
    // multiplier) gets shaved AGAIN, so a published 2124 kbps effectively
    // becomes 1699 kbps — awkwardly close to the 1800 kbps 480p rung boundary,
    // producing unpredictable rung picks on borderline decisions. Setting
    // bitrate-limit=1.0 makes our published ceiling map directly to rung
    // boundaries. Does NOT disable hlsdemux's own per-segment ABR
    // measurements — it still picks the min of (its own estimate,
    // connection-speed). This is a small alignment tuning, not a hard lock.
    GstElementFactory* factory = gst_element_get_factory(element);
    if (factory && g_strcmp0(gst_plugin_feature_get_name(
                                 GST_PLUGIN_FEATURE(factory)),
                             "hlsdemux2") == 0) {
      self->ConfigureAdaptiveDemux2(element);
    } else {
      // Legacy playbin's decodebin autoplugs hlsdemux2 first (rank primary+1),
      // discards it, then falls back to hlsdemux (device log 2026-11-02:
      // hlsdemux2-0 then hlsdemux0 within 5 ms). hls_demux_ now points at the
      // legacy demuxer, so drop the hlsdemux2 mode or ABR would poll a
      // property it lacks and ignore the http-source samples it still needs.
      if (self->adaptive_demux2_.exchange(false)) {
        std::cout << "ABR: hlsdemux2 was replaced by " << name
                  << " — using legacy demuxer handling" << std::endl;
      }
      GObjectClass* klass = G_OBJECT_GET_CLASS(element);
      if (g_object_class_find_property(klass, "bitrate-limit")) {
        g_object_set(element, "bitrate-limit", 1.0f, NULL);
        std::cout
            << "ABR: set hlsdemux bitrate-limit=1.0 (removes default 0.8 shave)"
            << std::endl;
      }
    }
  } else if (name && (g_str_has_prefix(name, "decodebin") ||
                      g_str_has_prefix(name, "uridecodebin"))) {
    if (g_signal_lookup("autoplug-select", G_OBJECT_TYPE(element)) != 0) {
      g_signal_connect(element, "autoplug-select",
                       G_CALLBACK(GstVideoPlayer::AutoplugSelectCallback),
                       self);
      std::cout << "CODEC-POLICY: attached decoder selection filter to "
                << name << std::endl;
    }
    if (g_signal_lookup("select-stream", G_OBJECT_TYPE(element)) != 0) {
      g_signal_connect(element, "select-stream",
                       G_CALLBACK(GstVideoPlayer::SelectStreamCallback), self);
      std::cout << "CODEC-POLICY: attached stream selection filter to "
                << name << std::endl;
    }
  } else if (name && (g_str_has_prefix(name, "souphttpsrc") ||
                      g_str_has_prefix(name, "curlhttpsrc"))) {
    // Segments DO cross the http source's src pad — probe here for real
    // per-segment throughput (size / download-time).
    GstPad* srcpad = gst_element_get_static_pad(element, "src");
    if (srcpad) {
      gst_pad_add_probe(srcpad, GST_PAD_PROBE_TYPE_BUFFER, AbrThroughputProbe,
                        self, NULL);
      gst_object_unref(srcpad);
      std::cout << "ABR: attached throughput probe to source: " << name
                << std::endl;
    }
  } else if (name && g_str_has_prefix(name, "multiqueue") &&
             self->use_playbin3_) {
    // playbin3 sizes its own buffering from buffer-duration/buffer-size
    // (legacy hlsdemux) or leaves it to hlsdemux2, and decodebin3's
    // multiqueue sits after that buffering — widening it would only move
    // data out of the measured buffer.
    std::cout << "MULTIQUEUE: playbin3 — leaving " << name << " at defaults"
              << std::endl;
  } else if (name && g_str_has_prefix(name, "multiqueue")) {
    // hlsdemux's downstream multiqueue defaults to a small queue. Keep its
    // time limit aligned with the current target so VOD can grow in stages;
    // live retains its existing 60-second / 20-MiB ceiling.
    const double target_secs = self->buffer_target_secs_.load();
    const guint max_bytes = self->is_live_
                                ? static_cast<guint>(20 * 1024 * 1024)
                                : std::max<guint>(
                                      10 * 1024 * 1024,
                                      static_cast<guint>(target_secs * 1024 * 1024));
    const guint64 max_time =
        static_cast<guint64>(target_secs * static_cast<double>(GST_SECOND));
    g_object_set(G_OBJECT(element), "max-size-buffers", (guint)0,
                 "max-size-bytes", max_bytes, "max-size-time", max_time,
                 NULL);
    std::cout << "MULTIQUEUE: widened limits on " << name
              << " (time=" << static_cast<int>(target_secs)
              << "s bytes=" << max_bytes / (1024 * 1024)
              << "MB buffers=unlimited)" << std::endl;
  }
  g_free(name);
}

bool GstVideoPlayer::IsVideoCodecAllowed(const GstCaps* caps) const {
  if (!caps || gst_caps_is_empty(caps)) {
    return true;
  }

  bool saw_encoded_video = false;
  for (guint i = 0; i < gst_caps_get_size(caps); ++i) {
    const GstStructure* structure = gst_caps_get_structure(caps, i);
    const gchar* media_type = gst_structure_get_name(structure);
    if (!media_type || !g_str_has_prefix(media_type, "video/")) {
      continue;
    }
    if (g_str_has_prefix(media_type, "video/x-raw")) {
      return true;
    }

    // These are containers or demuxer inputs, not video codecs. They must be
    // allowed through so decodebin can reach the elementary H.264/AV1 stream
    // inside them. In particular, rejecting video/mpegts prevents tsdemux
    // from ever exposing the actual codec.
    if (g_strcmp0(media_type, "video/mpegts") == 0 ||
        g_strcmp0(media_type, "video/mp2t") == 0 ||
        g_strcmp0(media_type, "video/quicktime") == 0 ||
        g_strcmp0(media_type, "video/x-matroska") == 0 ||
        g_strcmp0(media_type, "video/x-flv") == 0 ||
        g_strcmp0(media_type, "application/x-hls") == 0 ||
        g_strcmp0(media_type, "application/vnd.apple.mpegurl") == 0 ||
        g_strcmp0(media_type, "application/dash+xml") == 0) {
      return true;
    }

    saw_encoded_video = true;

    std::string codec;
    if (g_str_has_prefix(media_type, "video/x-h264")) {
      codec = "h264";
    } else if (g_str_has_prefix(media_type, "video/x-av1")) {
      codec = "av1";
    } else if (g_str_has_prefix(media_type, "video/x-h265") ||
               g_str_has_prefix(media_type, "video/x-hevc")) {
      codec = "hevc";
    } else if (g_str_has_prefix(media_type, "video/x-vp9")) {
      codec = "vp9";
    } else if (g_str_has_prefix(media_type, "video/x-vp8")) {
      codec = "vp8";
    } else if (g_str_has_prefix(media_type, "video/mpeg")) {
      codec = "mpeg";
    } else {
      // Unknown encoded video is not safe to select under an explicit codec
      // policy. Add its normalized name to the policy when supporting it.
      codec = media_type;
    }

    if (std::find(supported_video_codecs_.begin(),
                  supported_video_codecs_.end(),
                  codec) != supported_video_codecs_.end()) {
      return true;
    }
  }

  return !saw_encoded_video;
}

// static
gint GstVideoPlayer::AutoplugSelectCallback(
    GstElement* /*decodebin*/, GstPad* /*pad*/, GstCaps* caps,
    GstElementFactory* factory, gpointer user_data) {
  auto* self = reinterpret_cast<GstVideoPlayer*>(user_data);
  if (self->IsVideoCodecAllowed(caps)) {
    return kAutoplugSelectTry;
  }

  gchar* caps_text = gst_caps_to_string(caps);
  const gchar* factory_name = gst_plugin_feature_get_name(
      GST_PLUGIN_FEATURE(factory));
  std::cout << "CODEC-POLICY: rejecting unsupported video caps "
            << (caps_text ? caps_text : "<unknown>") << " for decoder "
            << (factory_name ? factory_name : "<unknown>") << std::endl;
  g_free(caps_text);
  return kAutoplugSelectSkip;
}

// static
gboolean GstVideoPlayer::SelectStreamCallback(
    GstElement* /*decodebin*/, GstStreamCollection* /*collection*/,
    GstStream* stream, gpointer user_data) {
  auto* self = reinterpret_cast<GstVideoPlayer*>(user_data);
  GstCaps* caps = gst_stream_get_caps(stream);
  const gboolean allowed = self->IsVideoCodecAllowed(caps) ? TRUE : FALSE;
  if (!allowed) {
    gchar* caps_text = caps ? gst_caps_to_string(caps) : nullptr;
    std::cout << "CODEC-POLICY: rejecting unsupported stream caps "
              << (caps_text ? caps_text : "<unknown>") << std::endl;
    g_free(caps_text);
  }
  if (caps) {
    gst_caps_unref(caps);
  }
  return allowed;
}

// static
GstPadProbeReturn GstVideoPlayer::AbrThroughputProbe(GstPad* /*pad*/,
                                                     GstPadProbeInfo* info,
                                                     gpointer user_data) {
  auto* self = reinterpret_cast<GstVideoPlayer*>(user_data);
  GstBuffer* buf = GST_PAD_PROBE_INFO_BUFFER(info);
  if (!buf) return GST_PAD_PROBE_OK;

  const gsize size = gst_buffer_get_size(buf);
  const auto now = std::chrono::steady_clock::now();
  if (!self->first_network_chunk_logged_.exchange(true)) {
    self->LogPlaybackStartup("first_hls_network_chunk",
                             "bytes=" + std::to_string(size));
  }

  // Bump the monotonic total FIRST, outside the mutex. The preroll gate reads
  // this without contending for abr_mutex_ so it stays responsive even while
  // the streaming thread is mid-burst-close.
  self->total_bytes_fetched_.fetch_add(size, std::memory_order_relaxed);

  std::lock_guard<std::mutex> lock(self->abr_mutex_);
  // An idle gap separates one segment download from the next.
  if (self->burst_bytes_ > 0 &&
      now - self->burst_last_rx_ > std::chrono::milliseconds(250)) {
    self->CloseBurstLocked();
  }
  if (self->burst_bytes_ == 0) self->burst_start_ = now;
  self->burst_bytes_ += size;
  self->burst_last_rx_ = now;
  return GST_PAD_PROBE_OK;
}

// Caller holds abr_mutex_.
void GstVideoPlayer::CloseBurstLocked() {
  const double secs = std::chrono::duration_cast<std::chrono::duration<double>>(
                          burst_last_rx_ - burst_start_)
                          .count();
  // Skip playlist refreshes and degenerate timings — only segment-sized
  // transfers measured over a meaningful window are useful samples.
  // With hlsdemux2 the http source only carries playlists; samples come from
  // PollAdaptiveDemuxBandwidth() instead.
  if (!adaptive_demux2_.load() && burst_bytes_ >= 64 * 1024 && secs > 0.05) {
    const double throughput_bps =
        static_cast<double>(burst_bytes_) * 8.0 / secs;
    last_segment_bytes_ = burst_bytes_;
    last_segment_download_secs_ = secs;
    last_segment_throughput_bps_ = throughput_bps;
    abr_samples_.push_back(throughput_bps);
    while (abr_samples_.size() > 16) abr_samples_.pop_front();

    std::cout << "NETWORK: Actual measured throughput: throughput = "
              << burst_bytes_ << " bytes / " << secs << " seconds"
              << " = "
              << static_cast<int>((static_cast<double>(burst_bytes_) / secs) /
                                  1024.0)
              << " KB/s (" << static_cast<int>(throughput_bps / 1000.0)
              << " kbps)" << std::endl;
    if (!first_http_burst_logged_.exchange(true)) {
      LogPlaybackStartup(
          "first_http_burst_complete",
          "bytes=" + std::to_string(burst_bytes_) + " downloadMs=" +
              std::to_string(static_cast<int64_t>(secs * 1000.0)));
    }
  }
  burst_bytes_ = 0;
}

void GstVideoPlayer::StartAbrEngine() {
  if (abr_running_.exchange(true)) return;
  last_upswitch_time_ = std::chrono::steady_clock::now();
  abr_thread_ = std::thread([this]() {
    while (true) {
      {
        std::unique_lock<std::mutex> lock(abr_mutex_);
        abr_cv_.wait_for(lock, std::chrono::seconds(1));
      }
      if (!abr_running_.load()) break;
      AbrTick();
    }
  });
}

void GstVideoPlayer::StopAbrEngine() {
  abr_running_.store(false);
  abr_cv_.notify_all();
  if (abr_thread_.joinable()) {
    abr_thread_.join();
  }
}

void GstVideoPlayer::UpdateVodBufferRamp() {
  if (is_live_ || vod_buffer_ramp_stage_ >= 3 || !gst_.pipeline) return;

  double buffered_secs = -1.0;
  gint64 position = 0;
  const bool has_position =
      gst_element_query_position(gst_.pipeline, GST_FORMAT_TIME, &position);
  GstQuery* query = gst_query_new_buffering(GST_FORMAT_TIME);
  if (query && gst_element_query(gst_.pipeline, query)) {
    GstFormat format = GST_FORMAT_TIME;
    gint64 start = 0;
    gint64 stop = -1;
    gint64 estimated_total = -1;
    gst_query_parse_buffering_range(query, &format, &start, &stop,
                                    &estimated_total);
    if (format == GST_FORMAT_TIME && has_position && stop >= position) {
      buffered_secs = static_cast<double>(stop - position) /
                      static_cast<double>(GST_SECOND);
    }
  }
  if (query) gst_query_unref(query);

  if (buffered_secs < 0.0) {
    const int percent = last_buffering_percent_.load();
    if (percent < 0) return;
    buffered_secs = (static_cast<double>(percent) / 100.0) *
                    buffer_target_secs_.load();
  }

  const double current_target = buffer_target_secs_.load();
  if (buffered_secs + 0.25 < current_target) return;

  const double next_target = kVodBufferTargetsSecs[vod_buffer_ramp_stage_++];
  std::cout << "VOD-BUFFER: ramp " << static_cast<int>(current_target) << "s -> "
            << static_cast<int>(next_target) << "s at occupancy="
            << static_cast<int>(buffered_secs) << "s" << std::endl;
  ApplyBufferTarget(next_target);
}

void GstVideoPlayer::ApplyBufferTarget(double seconds) {
  if (seconds <= 0.0 || !gst_.pipeline || !gst_.playbin) return;
  buffer_target_secs_.store(seconds);
  const auto target_ns = static_cast<gint64>(seconds * GST_SECOND);
  const auto target_bytes = static_cast<gint>(seconds * 1024 * 1024);
  g_object_set(gst_.playbin, "buffer-duration", target_ns, "buffer-size",
               target_bytes, NULL);

  GstElement* demux = nullptr;
  {
    std::lock_guard<std::mutex> lock(abr_mutex_);
    if (hls_demux_) demux = GST_ELEMENT(gst_object_ref(hls_demux_));
  }
  if (demux) {
    SetNumericProperty(demux, "max-buffering-time",
                       static_cast<double>(target_ns));
    SetNumericProperty(demux, "high-watermark-time",
                       static_cast<double>(target_ns));
    gst_object_unref(demux);
  }

  // Legacy hlsdemux is bounded by its downstream multiqueue. Grow that queue
  // with the goal so it cannot cap the staged buffer at the initial target.
  if (!use_playbin3_) {
    GstIterator* iterator = gst_bin_iterate_recurse(GST_BIN(gst_.pipeline));
    if (iterator) {
      GValue item = G_VALUE_INIT;
      while (gst_iterator_next(iterator, &item) == GST_ITERATOR_OK) {
        auto* element = GST_ELEMENT(g_value_get_object(&item));
        gchar* name = gst_element_get_name(element);
        if (name && g_str_has_prefix(name, "multiqueue")) {
          g_object_set(G_OBJECT(element), "max-size-buffers", (guint)0,
                       "max-size-bytes", static_cast<guint>(target_bytes),
                       "max-size-time", static_cast<guint64>(target_ns), NULL);
        }
        g_free(name);
        g_value_reset(&item);
      }
      if (G_VALUE_TYPE(&item) != 0) g_value_unset(&item);
      gst_iterator_free(iterator);
    }
  }
}

// adaptivedemux2 (hlsdemux2) setup. Our ABR engine stays in charge: it keeps
// steering through connection-bitrate exactly as it steers legacy hlsdemux
// through connection-speed, so the ABR_RESTART protection for live
// down-switches (bcm2835 S_FMT) is unchanged.
void GstVideoPlayer::ConfigureAdaptiveDemux2(GstElement* demux) {
  adaptive_demux2_.store(true);
  std::cout << "ABR: hlsdemux2 (adaptivedemux2) detected" << std::endl;

  // Same reasoning as legacy bitrate-limit=1.0 (task #50): our published rate
  // is already safety-shaved, don't let the demuxer shave it again.
  if (SetNumericProperty(demux, "bandwidth-target-ratio", 1.0)) {
    std::cout << "ABR: set hlsdemux2 bandwidth-target-ratio=1.0" << std::endl;
  }
  // playbin forwards its connection-speed to legacy hlsdemux; hlsdemux2 gets
  // the cold-start rung directly.
  if (startup_conn_kbps_ > 0) {
    SetConnectionSpeedKbps(demux, startup_conn_kbps_);
    std::cout << "STARTUP-RUNG: hlsdemux2 connection rate "
              << startup_conn_kbps_ << "kbps" << std::endl;
  }
  if (!abr_switching_enabled_) {
    const bool width_ok = SetNumericProperty(demux, "max-video-width",
                                             kPinnedMaxVideoWidth);
    const bool height_ok = SetNumericProperty(demux, "max-video-height",
                                              kPinnedMaxVideoHeight);
    if (width_ok && height_ok) {
      std::cout << "STARTUP-RUNG: hlsdemux2 max-video " << kPinnedMaxVideoWidth
                << "x" << kPinnedMaxVideoHeight << std::endl;
    } else {
      std::cout << "STARTUP-RUNG: hlsdemux2 has no max-video-width/height — "
                   "720p pin relies on the connection rate alone"
                << std::endl;
    }
  }
  // hlsdemux2 buffers internally and posts the BUFFERING messages itself.
  // Align its initial watermarks with the current buffer target; VOD raises
  // these as its staged buffer ramp advances.
  const double initial_target_ns =
      buffer_target_secs_.load() * static_cast<double>(GST_SECOND);
  SetNumericProperty(demux, "max-buffering-time", initial_target_ns);
  SetNumericProperty(demux, "high-watermark-time", initial_target_ns);
  for (const char* prop :
       {"max-buffering-time", "high-watermark-time",
        "low-watermark-time"}) {
    double value = 0.0;
    if (GetNumericProperty(demux, prop, &value)) {
      std::cout << "BUFFERING: hlsdemux2 " << prop << "="
                << static_cast<guint64>(value / GST_MSECOND) << "ms"
                << std::endl;
    } else {
      std::cout << "BUFFERING: hlsdemux2 has no " << prop << std::endl;
    }
  }

  g_signal_connect(demux, "pad-added", G_CALLBACK(AdaptiveDemuxPadAdded),
                   this);
}

// static
void GstVideoPlayer::AdaptiveDemuxPadAdded(GstElement* /*demux*/, GstPad* pad,
                                           gpointer user_data) {
  if (GST_PAD_DIRECTION(pad) != GST_PAD_SRC) return;
  gst_pad_add_probe(pad, GST_PAD_PROBE_TYPE_BUFFER, AdaptiveDemuxOutputProbe,
                    user_data, NULL);
}

// Preroll progress for hlsdemux2: bytes leaving the demuxer stand in for the
// bytes the http source pad used to see. Before the first frame nothing
// downstream is full yet, so output keeps pace with downloads.
// static
GstPadProbeReturn GstVideoPlayer::AdaptiveDemuxOutputProbe(
    GstPad* /*pad*/, GstPadProbeInfo* info, gpointer user_data) {
  auto* self = reinterpret_cast<GstVideoPlayer*>(user_data);
  GstBuffer* buf = GST_PAD_PROBE_INFO_BUFFER(info);
  if (!buf) return GST_PAD_PROBE_OK;
  const gsize size = gst_buffer_get_size(buf);
  if (!self->first_network_chunk_logged_.exchange(true)) {
    self->LogPlaybackStartup("first_hls_network_chunk",
                             "bytes=" + std::to_string(size));
  }
  self->total_bytes_fetched_.fetch_add(size, std::memory_order_relaxed);
  return GST_PAD_PROBE_OK;
}

// Throughput samples for hlsdemux2. It measures each segment download itself
// and exposes the result as current-bandwidth (bits/sec); a new value means a
// new segment finished, which is what one http-source burst meant before.
void GstVideoPlayer::PollAdaptiveDemuxBandwidth() {
  GstElement* demux = nullptr;
  {
    std::lock_guard<std::mutex> lock(abr_mutex_);
    if (hls_demux_) demux = GST_ELEMENT(gst_object_ref(hls_demux_));
  }
  if (!demux) return;
  double bandwidth_bps = 0.0;
  const bool ok = GetNumericProperty(demux, "current-bandwidth", &bandwidth_bps);
  gst_object_unref(demux);
  if (!ok) {
    static std::atomic<bool> missing_logged{false};
    if (!missing_logged.exchange(true)) {
      std::cerr << "ABR: hlsdemux2 has no current-bandwidth — no throughput "
                   "samples, demuxer stays on the cold-start rate"
                << std::endl;
    }
    return;
  }
  const auto bps = static_cast<guint64>(bandwidth_bps);
  if (bps == 0 || bps == last_demux2_bandwidth_bps_) return;
  last_demux2_bandwidth_bps_ = bps;
  demux2_segments_completed_.fetch_add(1, std::memory_order_relaxed);

  std::lock_guard<std::mutex> lock(abr_mutex_);
  abr_samples_.push_back(bandwidth_bps);
  while (abr_samples_.size() > 16) abr_samples_.pop_front();
  last_segment_throughput_bps_ = bandwidth_bps;
  std::cout << "NETWORK: hlsdemux2 current-bandwidth = "
            << static_cast<int>(bandwidth_bps / 1000.0) << " kbps"
            << std::endl;
}

void GstVideoPlayer::AbrTick() {
  UpdateVodBufferRamp();
  if (adaptive_demux2_.load()) PollAdaptiveDemuxBandwidth();
  std::deque<double> samples;
  GstElement* demux = nullptr;
  {
    std::lock_guard<std::mutex> lock(abr_mutex_);
    const auto now = std::chrono::steady_clock::now();
    if (burst_bytes_ > 0) {
      if (now - burst_last_rx_ > std::chrono::milliseconds(250)) {
        // Transfer finished and no new segment started yet.
        CloseBurstLocked();
      } else if (now - burst_start_ > std::chrono::seconds(3)) {
        // Saturated link: data flows continuously with no idle gaps, so
        // bursts never close on their own — sample the running transfer.
        CloseBurstLocked();
      }
    }
    samples = abr_samples_;
    if (hls_demux_) demux = GST_ELEMENT(gst_object_ref(hls_demux_));
  }

  if (!demux) return;
  // Require more samples before the very first publish so the initial rung
  // pick is based on a stable estimate. The prior 2-sample threshold could
  // land 240p or 360p on a link that could actually sustain 720p — then
  // every 30 s the up-switch dwell would let us climb one rung at a time,
  // producing the visible 240p→360p→480p→720p walk-through. 5 samples is
  // ~5 seconds of measurement on a live stream, still fast enough to keep
  // startup responsive. Subsequent decisions still work off the same 16-
  // sample window; only the "first estimate" branch cares about this.
  const size_t kFirstEstimateMinSamples = 5;
  if (published_kbps_ == 0 && samples.size() < kFirstEstimateMinSamples) {
    gst_object_unref(demux);
    return;
  }
  if (samples.size() < 2) {
    gst_object_unref(demux);
    return;
  }

  // --- Prediction ---
  const size_t n = samples.size();
  const size_t window = std::min<size_t>(n, 8);
  double mean = 0.0, hm_denom = 0.0;
  for (size_t i = n - window; i < n; ++i) {
    mean += samples[i];
    hm_denom += 1.0 / samples[i];
  }
  mean /= window;
  const double harmonic = window / hm_denom;  // robust vs. one fast burst
  double variance = 0.0;
  for (size_t i = n - window; i < n; ++i) {
    variance += (samples[i] - mean) * (samples[i] - mean);
  }
  const double cv = mean > 0 ? std::sqrt(variance / window) / mean : 0.0;
  const double fast = (samples[n - 1] + samples[n - 2]) / 2.0;  // recency

  // Sustainable estimate: the cautious of recent vs. long-run, discounted
  // by jitter — an erratic link earns a lower promise than a steady one.
  double predicted_bps = std::min(fast, harmonic);
  predicted_bps *= std::min(1.0, std::max(0.5, 1.0 - 0.5 * cv));

  // --- Buffer health ---
  const int pct = last_buffering_percent_.load();
  double buffer_secs =
      pct < 0 ? (is_live_ ? 20.0 : 0.0)
              : (static_cast<double>(pct) / 100.0) *
                    buffer_target_secs_.load();
  if (!is_live_) {
    gint64 position = 0;
    const bool has_position =
        gst_element_query_position(gst_.pipeline, GST_FORMAT_TIME, &position);
    GstQuery* query = gst_query_new_buffering(GST_FORMAT_TIME);
    if (query && gst_element_query(gst_.pipeline, query)) {
      GstFormat format = GST_FORMAT_TIME;
      gint64 start = 0;
      gint64 stop = -1;
      gint64 estimated_total = -1;
      gst_query_parse_buffering_range(query, &format, &start, &stop,
                                      &estimated_total);
      if (format == GST_FORMAT_TIME && has_position && stop >= position) {
        buffer_secs = static_cast<double>(stop - position) /
                      static_cast<double>(GST_SECOND);
      }
    }
    if (query) gst_query_unref(query);

    // Keep the VOD startup rung low while the initial buffer grows to 14 s.
    // The first 4-second segment can play immediately; the first bandwidth
    // selection happens only after that initial cushion is established.
    if (abr_switching_enabled_ && published_kbps_ == 0 &&
        buffer_secs < kVodAbrReadyBufferSecs) {
      gst_object_unref(demux);
      return;
    }
  }

  // Scaled alongside kBufferTargetSecs 30 -> 60 (task #60). Emergency zone
  // now 0-12 s (was 0-6), cautious 12-30 (was 6-15), comfortable >= 30
  // (was >= 15). Same fractions of the target — same ABR discipline.
  double safety;
  if (buffer_secs < 12.0) {
    safety = 0.50;  // emergency: survival beats quality
  } else if (buffer_secs < 30.0) {
    safety = 0.65;  // cautious: rebuild cushion first
  } else {
    safety = 0.85;  // comfortable: ride quality close to the estimate
  }

  guint64 target_kbps = static_cast<guint64>(predicted_bps * safety / 1000.0);
  if (target_kbps < 100) target_kbps = 100;  // keep the lowest rung reachable

  // --- Anti-flap policy (buffer-aware) ---
  // The buffer, not the raw estimate, decides down-switches. A full cushion
  // proves the current rung is sustainable, so we ignore estimate drops until
  // the buffer actually starts draining — this kills the quality pumping seen
  // when every noisy dip at buffer=30s triggered a "bandwidth drop".
  const auto now = std::chrono::steady_clock::now();
  bool publish = false;
  const char* reason = "";
  const bool is_drop = target_kbps * 5 <= published_kbps_ * 4;  // >=20% below

  // Track whether the decoder is actively delivering frames. Used by the
  // buffer-emergency branch (task #34) to skip a false ABR_RESTART when the
  // multiqueue transiently drained but the decoder is still feeding frames
  // from already-buffered content. If frames_handed_off_ advanced since the
  // last tick, refresh the timestamp. Otherwise leave it — the age of the
  // timestamp tells us how long since a frame last arrived.
  const uint64_t frames_now =
      frames_handed_off_.load(std::memory_order_relaxed);
  if (frames_now != abr_last_seen_frames_) {
    abr_last_seen_frames_ = frames_now;
    abr_last_frame_advance_time_ = now;
  }
  // If we've never seen frames advance in AbrTick (first tick post-Init, or
  // pipeline hasn't produced frames yet), treat as "very stale" so the
  // buffer-emergency gate below doesn't defer on missing data.
  constexpr int64_t kStaleFramesUnknownMs = 60000;
  const int64_t frames_stale_ms =
      abr_last_frame_advance_time_.time_since_epoch().count() == 0
          ? kStaleFramesUnknownMs
          : std::chrono::duration_cast<std::chrono::milliseconds>(
                now - abr_last_frame_advance_time_)
                .count();

  // Calm-mode global cooldown (task #46, 2026-08-17). After ANY ABR decision,
  // block the next decision for kPostAbrDecisionCooldownSecs. Buffer-emergency
  // is exempt: buffer < 12 s (task #60 rescaled from 6 s) is survival,
  // cooldown does not apply.
  const bool cooldown_served =
      last_abr_decision_time_.time_since_epoch().count() == 0 ||
      now - last_abr_decision_time_ >
          std::chrono::seconds(kPostAbrDecisionCooldownSecs);

  if (published_kbps_ == 0) {
    publish = true;
    reason = "first estimate";
    abr_drop_ticks_ = 0;
    abr_undershoot_ticks_ = 0;
    abr_trapped_ticks_ = 0;
    first_publish_time_ = now;
  } else if (buffer_secs < 12.0 && target_kbps < published_kbps_) {
    // Buffer emergency candidate. Frame-arrival gate (task #34, 2026-08-29):
    // if the decoder is still delivering frames within the last 2 s, the
    // buffer dip is transient — playbin's multiqueue drained briefly (e.g.
    // hlsdemux HTTP source reconnected, manifest refresh, segment boundary)
    // but the decoder is coping from already-buffered content while the
    // queue refills. Firing ABR_RESTART here tears down a working pipeline
    // for the visible ~15-20 s teardown cost the user sees as "sudden blank
    // screen after buffer collapse."
    //
    // Device log 2026-08-29 01:58:04-06 captured this exactly:
    //   01:58:04  Buffer 60s -> 5s (collapse)
    //   01:58:05  ABR_RESTART fired, frames still advancing 68114
    //   01:58:06  Frames 68174 (30 fps continuing through the "emergency")
    //   Followed by preventable teardown.
    //
    // If frames stopped >=2 s ago, the pipeline really IS wedged and an
    // ABR_RESTART is warranted (watchdog would fire at 10 s anyway).
    if (frames_stale_ms < 2000) {
      std::cout << "ABR: buffer emergency deferred — frames advancing "
                << "(no_frame_ms=" << frames_stale_ms
                << ", buffer=" << static_cast<int>(buffer_secs) << "s)"
                << std::endl;
      abr_drop_ticks_ = 0;
      abr_undershoot_ticks_ = 0;
      abr_trapped_ticks_ = 0;
    } else {
      // Buffer emergency: cushion nearly gone AND frames not arriving — the
      // only instant down-switch path AND the only branch exempt from the
      // calm-mode cooldown. Deliberately does NOT stamp last_downswitch_time_:
      // survival beats the anti-thrash dwell. Threshold scaled 6 -> 12 s
      // (task #60) alongside the doubled kBufferTargetSecs.
      publish = true;
      reason = "buffer emergency";
      abr_drop_ticks_ = 0;
      abr_undershoot_ticks_ = 0;
      abr_trapped_ticks_ = 0;
    }
  } else if (!cooldown_served) {
    // Global calm-mode cooldown active: skip all non-emergency decisions.
    // Reset counters so they don't over-accumulate during the quiet window
    // and produce a false "sustained" signal the moment cooldown clears.
    abr_drop_ticks_ = 0;
    abr_undershoot_ticks_ = 0;
    abr_trapped_ticks_ = 0;
  } else if (is_drop && buffer_secs < kHealthyBufferSecs) {
    // The buffer has meaningfully drained AND the estimate is >=20% down —
    // a real decline. Still require it to persist a few ticks so a single
    // dipped sample can't flap the rung.
    if (++abr_drop_ticks_ >= kSustainedDropTicks) {
      publish = true;
      reason = "bandwidth drop";
      abr_drop_ticks_ = 0;
      abr_undershoot_ticks_ = 0;
      abr_trapped_ticks_ = 0;
      last_downswitch_time_ = now;
    } else {
      std::cout << "ABR: drop deferred (" << abr_drop_ticks_ << "/"
                << kSustainedDropTicks
                << ") buffer=" << static_cast<int>(buffer_secs)
                << "s cv=" << static_cast<int>(cv * 100) << "%" << std::endl;
    }
  } else if (predicted_bps / 1000.0 <
                 static_cast<double>(published_kbps_) * 0.7 &&
             buffer_secs < kHealthyBufferSecs) {
    // Sustained-undershoot down-switch (task #46 tightened). Two gates:
    //   1. Predicted must be at least 30% below published (was any-below).
    //      A 5% dip on a jittery cv=90% link is noise; only a meaningful
    //      gap justifies rebuilding.
    //   2. Buffer must be below the healthy line. If the buffer is >= 15 s
    //      the current rung is empirically sustainable regardless of what
    //      predicted says — the samples might be off but the buffer is
    //      ground truth for what's actually being served. Suppressing this
    //      here is the biggest ABR-churn reduction in the calm-mode
    //      package. BBC News 2026-08-17 log showed 18 sustained-undershoot
    //      restarts, most with buffer=25-30s: under this rule, zero would
    //      have fired.
    //
    // Compare predicted vs published (NOT target vs published). target =
    // predicted × safety_multiplier, and safety is 0.85 at healthy buffer.
    // So target is always ~15% below predicted, and target < published
    // would fire spuriously whenever predicted is anywhere below ~115% of
    // published — even when the network is actually adequate.
    //
    // Device evidence for the branch working correctly: 2026-07-31
    // 18:22:11-18:23:41 held 1091 kbps published while predicted was
    // 446/517/257/307 kbps — 41-47% below published for four ticks with
    // draining buffer. Both new gates still fire on that scenario.
    abr_drop_ticks_ = 0;
    abr_trapped_ticks_ = 0;  // predicted below published — not trapped-low
    if (++abr_undershoot_ticks_ >= kSustainedUndershootTicks) {
      publish = true;
      reason = "sustained undershoot";
      abr_undershoot_ticks_ = 0;
      last_downswitch_time_ = now;
    } else {
      std::cout << "ABR: undershoot (" << abr_undershoot_ticks_ << "/"
                << kSustainedUndershootTicks
                << ") predicted=" << static_cast<int>(predicted_bps / 1000)
                << "kbps published=" << published_kbps_
                << "kbps buffer=" << static_cast<int>(buffer_secs) << "s"
                << std::endl;
    }
  } else {
    // No drop and predicted meets or exceeds 70% of published — reset drop
    // counters and consider an up-switch or trapped-rate escape.
    abr_drop_ticks_ = 0;
    abr_undershoot_ticks_ = 0;

    // TRAPPED-RATE ESCAPE. If predicted is far above published for several
    // consecutive ticks, the currently-published rate is starving the
    // pipeline. The buffer can't reach the healthy line because published is
    // too low; the normal up-switch gate never opens. Force an up-switch
    // regardless of buffer state. Device log 2026-08-03 14:14 held 177 kbps
    // for 6+ minutes while predicted was 6-18 Mbps — this branch would have
    // published a proper rate within ~5 seconds of the network recovering.
    //
    // Publish target_kbps directly (predicted × safety) rather than jumping
    // to full predicted — we want to escape the trap, not overshoot into a
    // rung the buffer can't afford yet.
    if (predicted_bps / 1000.0 >=
        static_cast<double>(published_kbps_) * kTrappedRateMultiplier) {
      if (++abr_trapped_ticks_ >= kTrappedRateTicks) {
        publish = true;
        reason = "trapped-rate escape";
        abr_trapped_ticks_ = 0;
        last_upswitch_time_ = now;
      } else {
        std::cout << "ABR: trapped (" << abr_trapped_ticks_ << "/"
                  << kTrappedRateTicks
                  << ") predicted=" << static_cast<int>(predicted_bps / 1000)
                  << "kbps published=" << published_kbps_
                  << "kbps buffer=" << static_cast<int>(buffer_secs) << "s"
                  << std::endl;
      }
    } else {
      abr_trapped_ticks_ = 0;
    }
    // Fall through to normal up-switch consideration below. If the trapped
    // escape published, its `publish=true` still holds; the normal up-switch
    // conditions won't re-fire because `publish` is already set.
    // Anti-thrash gate: after a non-emergency down-switch, hold the new rung
    // for kPostDownDwellSecs regardless of estimate before letting it climb
    // again. On device (11:20:29 drop -> 11:20:30 up-switch) the two decisions
    // fired one second apart on the same noisy sample window; the up-switch
    // often resolved to the very rung the drop had just left, producing
    // pipeline-visible churn for zero quality gain.
    const bool post_down_dwell_served =
        last_downswitch_time_.time_since_epoch().count() == 0 ||
        now - last_downswitch_time_ > std::chrono::seconds(kPostDownDwellSecs);
    // A "big jump" up-switch bypasses the up-switch dwell so we don't walk
    // through every intermediate rung (240p → 360p → 480p → 720p) on a
    // first-connect. Even here the calm-mode cooldown still applies (we
    // wouldn't have reached this branch if it hadn't been served).
    const bool big_jump_up = target_kbps >= published_kbps_ * 2;
    const bool up_dwell_served =
        now - last_upswitch_time_ > std::chrono::seconds(kUpSwitchDwellSecs);
    // Calm-mode cv gate: network too jittery to safely commit to a higher
    // rung. Applies only to up-switches; down-switches under high cv are
    // still fine (they move toward safety). BBC News 2026-08-17 10:47:05
    // fired an up-switch at cv=87% and crashed inside libc/libstdc++
    // during the in-place variant switch. cv=60% is the ceiling.
    const bool cv_stable_enough = cv <= kUpSwitchMaxCv;
    if (!publish && target_kbps * 4 >= published_kbps_ * 5 &&
        buffer_secs >= kHealthyBufferSecs && (up_dwell_served || big_jump_up) &&
        post_down_dwell_served && cv_stable_enough) {
      publish = true;  // >=25% headroom, healthy buffer, dwell served (or big
                       // jump), stable network
      reason = big_jump_up ? "up-switch (big jump)" : "up-switch";
      last_upswitch_time_ = now;
    } else if (!publish && !cv_stable_enough &&
               target_kbps * 4 >= published_kbps_ * 5 &&
               buffer_secs >= kHealthyBufferSecs &&
               (up_dwell_served || big_jump_up) && post_down_dwell_served &&
               ++abr_heartbeat_counter_ % 10 == 0) {
      std::cout << "ABR: up-switch deferred — cv=" << static_cast<int>(cv * 100)
                << "% exceeds " << static_cast<int>(kUpSwitchMaxCv * 100)
                << "% ceiling (target=" << target_kbps
                << "kbps published=" << published_kbps_
                << "kbps buffer=" << static_cast<int>(buffer_secs) << "s)"
                << std::endl;
    }
  }

  if (publish) {
    // SCOPE 1 (task #37, 2026-08-15): route any DOWN-switch through
    // ABR_RESTART instead of in-place SetConnectionSpeedKbps. The
    // bcm2835-codec V4L2 capture pool cannot shrink in place — hlsdemux
    // switching to a lower rung triggers a v4l2convert S_FMT that the
    // driver rejects with EINVAL. GStreamer's default retry logic then
    // fires 4-8 more failed S_FMT attempts. One clean rebuild replaces
    // the retry-storm entirely.
    //
    // TASK #46 (2026-08-17) extends this to route FRAGILE up-switches
    // through ABR_RESTART too. BBC News 2026-08-17 10:47:05 crashed
    // inside libc/libstdc++ heap primitives during an in-place up-
    // switch that fired on a pipeline barely 55 s old, 4 s after a
    // BUFFER-COLLAPSE. The GStreamer inputselector re-plug during the
    // in-place variant switch corrupted an internal std::string/vector
    // whose length was later handed to memcpy as an unsigned that had
    // been computed as end - start where end < start (register showed
    // x2 = 0xffffffffffffdea2 at crash — negative-cast-to-size_t).
    //
    // A pipeline is "fragile" if any of:
    //   - Age < kFragilePipelineSecs (60 s): cold-start throughput
    //     samples still stabilising, playbin's inner state still
    //     settling from preroll.
    //   - Recent BUFFER-COLLAPSE within kPostCollapseQuietSecs (30 s):
    //     playbin's inputselectors are re-plugging, in-place variant
    //     switches during that window race the re-plug.
    //
    // For fragile up-switches, route through ABR_RESTART. For steady-
    // state up-switches (mature pipeline, no recent collapse), remain
    // in-place — they benefit from playbin's live continuity and pool
    // growth works fine.
    //
    // Down-switches always route through ABR_RESTART regardless of
    // fragility (Scope 1 rule).
    //
    // Exclude first-estimate (published_kbps_ was 0 before this tick's
    // update) because that's the initial-connect publish path, not a
    // switch. Also exclude same-rate republish.
    const bool is_down_switch =
        published_kbps_ > 0 && target_kbps < published_kbps_;
    const bool is_up_switch =
        published_kbps_ > 0 && target_kbps > published_kbps_;
    // Fragile-up-switch check (only computed for up-switches).
    bool up_is_fragile = false;
    std::string fragile_reason;
    if (is_up_switch) {
      // Pipeline age.
      if (first_publish_time_.time_since_epoch().count() > 0 &&
          now - first_publish_time_ <
              std::chrono::seconds(kFragilePipelineSecs)) {
        up_is_fragile = true;
        fragile_reason = "young pipeline";
      }
      // Recent BUFFER-COLLAPSE.
      const int64_t collapse_ns =
          last_buffer_collapse_ns_.load(std::memory_order_relaxed);
      if (collapse_ns > 0) {
        const auto collapse_tp = std::chrono::steady_clock::time_point(
            std::chrono::nanoseconds(collapse_ns));
        if (now - collapse_tp < std::chrono::seconds(kPostCollapseQuietSecs)) {
          up_is_fragile = true;
          fragile_reason = fragile_reason.empty()
                               ? "recent buffer-collapse"
                               : fragile_reason + " + recent buffer-collapse";
        }
      }
    }

    published_kbps_ = target_kbps;
    last_abr_decision_time_ = now;

    // VOD safety gate (task #47, 2026-08-20). ABR_RESTART emission is only
    // safe when the consumer (soatv) has a reconnect + snapshot handler.
    // live_tv_player_widget has one; movie_and_tv_shows_player_widget does
    // NOT — it just prints '❌ Movie error' and never rebuilds. If we
    // emitted ABR_RESTART on VOD, playback would die silently on any
    // down-switch or fragile up-switch. Route VOD switches in-place
    // instead: bcm2835-codec's pool-shrink crash class is far less
    // frequent on VOD (CDN-served pre-encoded segments, low cv, stable
    // buffer) than on live, and the VOD user experience of a smooth
    // in-place variant switch is what user tested and validated 2026-
    // 08-20. If we later ship ABR_RESTART handling on the VOD widget
    // (proper snapshot + position preservation), this gate can be
    // relaxed.
    const bool allow_abr_restart = is_live_;

    if (!abr_switching_enabled_) {
      // Observe-only: record the decision and how it would have been applied,
      // but leave the demuxer on its pinned rate. published_kbps_ above is now
      // the shadow rate, so later ticks keep reasoning from this decision.
      const bool would_restart =
          allow_abr_restart &&
          (is_down_switch || (is_up_switch && up_is_fragile));
      std::cout << "ABR[observe-only]: would "
                << (is_down_switch ? "down-switch"
                                   : is_up_switch ? "up-switch" : "set rate")
                << " to " << target_kbps << "kbps via "
                << (would_restart ? "ABR_RESTART" : "in-place") << " ("
                << reason
                << (up_is_fragile ? ", fragile: " + fragile_reason
                                  : std::string())
                << ", predicted=" << static_cast<int>(predicted_bps / 1000)
                << "kbps cv=" << static_cast<int>(cv * 100)
                << "% buffer=" << static_cast<int>(buffer_secs) << "s)"
                << std::endl;
      gst_object_unref(demux);
      return;
    }

    if (is_down_switch && allow_abr_restart) {
      std::string msg =
          "ABR_RESTART: down-switch to " + std::to_string(target_kbps) +
          "kbps (" + reason +
          ", buffer=" + std::to_string(static_cast<int>(buffer_secs)) + "s)";
      std::cout << "ABR: " << reason
                << " — routing as ABR_RESTART instead of in-place S_FMT: "
                << msg << std::endl;
      bool expected = false;
      if (error_notified_.compare_exchange_strong(expected, true)) {
        last_error_ = msg;
        stream_handler_->OnNotifyError(msg);
      }
    } else if (is_up_switch && up_is_fragile && allow_abr_restart) {
      // Task #46 fragile up-switch redirect (live-only after task #47).
      std::string msg =
          "ABR_RESTART: up-switch to " + std::to_string(target_kbps) +
          "kbps (" + reason + ", fragile: " + fragile_reason +
          ", buffer=" + std::to_string(static_cast<int>(buffer_secs)) +
          "s cv=" + std::to_string(static_cast<int>(cv * 100)) + "%)";
      std::cout << "ABR: " << reason
                << " — routing as ABR_RESTART (fragile: " << fragile_reason
                << "): " << msg << std::endl;
      bool expected = false;
      if (error_notified_.compare_exchange_strong(expected, true)) {
        last_error_ = msg;
        stream_handler_->OnNotifyError(msg);
      }
    } else {
      // In-place variant switch: safe on VOD (pool-shrink crash class is
      // rare with CDN-stable segments) and used for mature-pipeline steady-
      // state up-switches on live too.
      SetConnectionSpeedKbps(demux, target_kbps);
      std::cout << "ABR: " << reason << " — connection-speed=" << target_kbps
                << "kbps (predicted=" << static_cast<int>(predicted_bps / 1000)
                << "kbps cv=" << static_cast<int>(cv * 100)
                << "% buffer=" << static_cast<int>(buffer_secs)
                << "s safety=" << safety << ")"
                << (allow_abr_restart ? "" : " [VOD in-place]") << std::endl;
    }
  } else if (++abr_heartbeat_counter_ % 30 == 0) {
    std::cout << "ABR: holding " << published_kbps_
              << "kbps (predicted=" << static_cast<int>(predicted_bps / 1000)
              << "kbps cv=" << static_cast<int>(cv * 100)
              << "% buffer=" << static_cast<int>(buffer_secs)
              << "s samples=" << n << ")" << std::endl;
  }

  gst_object_unref(demux);
}

// static
GstBusSyncReply GstVideoPlayer::HandleGstMessage(GstBus* bus,
                                                 GstMessage* message,
                                                 gpointer user_data) {
  // Teardown in progress: the messages are about a pipeline being destroyed
  // (e.g. the playlist-error storm the old HLS source posts as its downloads
  // are cancelled). Handling them would query the pipeline and call into
  // Flutter from this streaming thread, which can deadlock with the thread
  // taking the pipeline to NULL. Drop them.
  if (reinterpret_cast<GstVideoPlayer*>(user_data)->tearing_down_.load()) {
    gst_message_unref(message);
    return GST_BUS_DROP;
  }

  // Capture every bus message into the ring buffer for post-collapse dumps.
  // Skip a couple of very-high-frequency types to keep the buffer meaningful —
  // BUFFERING fires many times per second on some streams and would flood the
  // ring, and QOS is nearly-per-frame. Everything else is worth remembering.
  const GstMessageType msg_type = GST_MESSAGE_TYPE(message);
  if (msg_type != GST_MESSAGE_BUFFERING && msg_type != GST_MESSAGE_QOS) {
    auto* outer_self = reinterpret_cast<GstVideoPlayer*>(user_data);
    const gchar* type_name = gst_message_type_get_name(msg_type);
    const gchar* src_name_c = GST_MESSAGE_SRC(message)
                                  ? GST_OBJECT_NAME(GST_MESSAGE_SRC(message))
                                  : "(none)";
    std::string extra;
    if (msg_type == GST_MESSAGE_ELEMENT) {
      const GstStructure* s = gst_message_get_structure(message);
      if (s) {
        const gchar* struct_name = gst_structure_get_name(s);
        if (struct_name) extra = std::string("name=") + struct_name;
      }
    } else if (msg_type == GST_MESSAGE_STATE_CHANGED &&
               GST_MESSAGE_SRC(message) ==
                   GST_OBJECT(outer_self->gst_.pipeline)) {
      GstState old_s, new_s, pending_s;
      gst_message_parse_state_changed(message, &old_s, &new_s, &pending_s);
      extra = std::string(gst_element_state_get_name(old_s)) + "->" +
              gst_element_state_get_name(new_s);
    }
    outer_self->PushBusMsgRing(type_name ? type_name : "?",
                               src_name_c ? src_name_c : "?", extra);
  }

  switch (msg_type) {
    case GST_MESSAGE_EOS: {
      auto* self = reinterpret_cast<GstVideoPlayer*>(user_data);
      // A LIVE stream has no end and must never "complete". souphttpsrc can
      // emit a spurious EOS on a live source (live edge, or a closed
      // keep-alive=FALSE connection) where curlhttpsrc did not. Marking
      // is_completed_ then makes GetCurrentPosition either SetSeek(0) (auto-
      // repeat → "Failed to seek" on live) or fire a 'completed' event the app
      // restarts from — BOTH replay the buffered window, and a repeating EOS
      // turns that into the "same buffer loops" bug (which appeared anywhere
      // from 10 to 95 min into playback).
      //
      // Gate on is_live_ (set in Preroll from NO_PREROLL) — the authoritative
      // live signal. The earlier duration>0 check was INERT because a live HLS
      // playlist reports a small sliding-window duration that looks like VOD.
      // On live: ignore EOS entirely; a genuine stop is recovered by the
      // frame-arrival watchdog. On VOD: complete normally.
      if (self->is_live_) {
        std::cout << "EOS on LIVE stream — ignoring (no completion/seek-0; "
                     "frame-arrival watchdog handles a real stop)"
                  << std::endl;
        break;
      }
      std::lock_guard<std::mutex> lock(self->mutex_event_completed_);
      self->is_completed_ = true;
      break;
    }
    case GST_MESSAGE_BUFFERING: {
      auto* self = reinterpret_cast<GstVideoPlayer*>(user_data);
      gint percent;
      gst_message_parse_buffering(message, &percent);

      const int previous_percent = self->last_buffering_percent_.load();
      if (percent != previous_percent) {
        self->last_buffering_percent_.store(percent);
        // hlsdemux2 runs with low-watermark-time=0, so it stays at 100% while
        // it holds any data and drops to 0% only when its queues run dry.
        // That transition is the live underrun hold's trigger.
        if (percent == 0 && previous_percent > 0) {
          self->buffering_empty_ticks_.store(
              std::chrono::steady_clock::now().time_since_epoch().count());
        }

        // Reset watchdog stall timer on any percent change (= buffer progress).
        {
          std::lock_guard<std::mutex> lock(self->watchdog_mutex_);
          self->last_buffering_progress_time_ =
              std::chrono::steady_clock::now();
        }
        self->watchdog_cv_.notify_one();

        // Notify buffering update to Flutter (UI only — never drives pipeline
        // state).
        self->stream_handler_->OnNotifyBufferingUpdate(percent);

        // NOTE: We deliberately do NOT pause/resume the pipeline on buffering
        // percentage. For a LIVE stream that approach is unsafe: when the
        // download starves the percent never climbs back to 100, so the resume
        // condition is unreachable and the pipeline wedges in PAUSED forever.
        // Two unsynchronized detached set_state() threads also raced to a
        // nondeterministic final state. Recovery from a real buffer stall is
        // handled by the watchdog Check 1 below (it fires OnNotifyError so
        // Flutter can re-authenticate and rebuild the pipeline).

        // No pipeline query here: this runs on a streaming thread, and a
        // query can block on a lock held by a concurrent state change.
        const int64_t position_ms = self->last_known_position_ms_.load();
        const bool has_position = position_ms > 0;
        const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::steady_clock::now() - self->buffering_log_start_time_);

        // Extended buffering stats: download rate and ETA (mpv-style).
        GstBufferingMode mode;
        gint avg_in_bps, avg_out_bps;
        gint64 buffering_left_ms;
        gst_message_parse_buffering_stats(message, &mode, &avg_in_bps,
                                          &avg_out_bps, &buffering_left_ms);

        std::cout << "BUFFERING: " << percent << "% elapsed=" << elapsed.count()
                  << "s";
        if (has_position) {
          std::cout << " pos=" << (position_ms / 1000) << "s";
        }
        if (avg_in_bps > 0) {
          std::cout << " dl=" << (avg_in_bps / 1024) << "KB/s";
        }
        if (buffering_left_ms > 0) {
          std::cout << " eta=" << (buffering_left_ms / 1000) << "s";
        }
        std::cout << " cache-target="
                  << static_cast<int>(self->buffer_target_secs_.load())
                  << "s from " << GST_MESSAGE_SRC_NAME(message)
                  << std::endl;
      }
      break;
    }
    case GST_MESSAGE_STATE_CHANGED: {
      // Log pipeline-level state transitions only (element noise is too
      // verbose).
      auto* self = reinterpret_cast<GstVideoPlayer*>(user_data);
      if (GST_MESSAGE_SRC(message) == GST_OBJECT(self->gst_.pipeline)) {
        GstState old_s, new_s, pending;
        gst_message_parse_state_changed(message, &old_s, &new_s, &pending);
        std::cout << "PIPELINE-STATE: " << gst_element_state_get_name(old_s)
                  << " -> " << gst_element_state_get_name(new_s);
        if (pending != GST_STATE_VOID_PENDING) {
          std::cout << " (pending " << gst_element_state_get_name(pending)
                    << ")";
        }
        std::cout << std::endl;
      }
      break;
    }
    case GST_MESSAGE_WARNING: {
      gchar* debug;
      GError* error;
      gst_message_parse_warning(message, &error, &debug);
      std::string error_msg =
          error->message ? error->message : "unknown warning";
      std::cout << "WARNING from " << GST_OBJECT_NAME(message->src) << ": "
                << error_msg;
      if (debug && debug[0]) std::cout << "\n  debug: " << debug;
      std::cout << std::endl;
      if (IsHttpUnavailable(error, debug)) {
        std::cout << "WARNING: treating as entitlement lapse on live stream"
                  << std::endl;
      }
      g_free(debug);
      g_error_free(error);
      break;
    }
    case GST_MESSAGE_ERROR: {
      auto* self = reinterpret_cast<GstVideoPlayer*>(user_data);
      gchar* debug;
      GError* error;
      gst_message_parse_error(message, &error, &debug);
      std::string error_msg = error->message ? error->message : "unknown error";
      std::cout << "ERROR from " << GST_OBJECT_NAME(message->src) << ": "
                << error_msg;
      if (debug && debug[0]) std::cout << "\n  debug: " << debug;
      std::cout << std::endl;
      // Let Preroll() handle a temporary exclusive-device collision. Sending
      // this to Dart immediately would trigger a reconnect before the native
      // silent-audio fallback can retry the same pipeline.
      if (IsAlsaDeviceBusy(error, debug)) {
        if (IsAlsaDeviceUnsupported(error, debug)) {
          self->audio_device_unsupported_.store(true);
        }
        self->audio_device_busy_.store(true);
        g_free(debug);
        g_error_free(error);
        break;
      }
      // Same failure, reported again by playsink under playbin3 ("Configured
      // audiosink audio_bin is not working"). Forwarding it made Dart
      // reconnect instead of letting Preroll() retry or fall back to silence.
      if (self->in_preroll_.load() && self->audio_device_busy_.load() &&
          IsAudioSinkNotWorking(error)) {
        std::cerr << "Preroll: playsink follow-up to the ALSA open failure "
                     "handled natively"
                  << std::endl;
        g_free(debug);
        g_error_free(error);
        break;
      }
      if (IsHttpUnavailable(error, debug)) {
        error_msg = std::string(kStreamUnavailablePrefix) + error_msg;
      } else if (IsChannelUnavailable(message, error, debug)) {
        error_msg = std::string(kChannelUnavailablePrefix) + error_msg;
      }
      g_free(debug);
      g_error_free(error);
      // Stop the watchdog then fire OnNotifyError exactly once, even if the
      // watchdog and GST_MESSAGE_ERROR race at the same 30s boundary.
      self->watchdog_running_.store(false);
      self->watchdog_cv_.notify_all();
      bool expected = false;
      if (self->error_notified_.compare_exchange_strong(expected, true)) {
        self->last_error_ = error_msg;
        self->stream_handler_->OnNotifyError(error_msg);
      }
      break;
    }
    default:
      break;
  }
  // A sync handler that returns GST_BUS_DROP owns the message and must unref
  // it (see GstBusSyncHandler in gstbus.h). Without this every bus message
  // leaked, and each holds a ref on its source, so every disposed pipeline and
  // all its elements stayed alive (~13 fds and ~6 MB per player start).
  gst_message_unref(message);
  return GST_BUS_DROP;
}
