#include "autofocus.h"
#include "strings.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace {

constexpr float kDegree = 3.14159265f / 180.0f;
// Playback that jumped this much further than the clock, or back: a seek
// (a stall while a stream buffers is not one).
constexpr double kSeekJump = 0.75;
constexpr double kSeekBack = 0.25;
// The whole eye picture changed this much (mean, 0..1) since the last
// measurement: a scene cut. Consecutive frames of a real clip differ by
// about 0.01, different scenes of it by 0.13 or more.
constexpr float kSceneCut = 0.06f;
constexpr double kTextInterval = 0.25;  // seconds between updates of the marker's distance
// The side probes' angle from the target: 0.003 / sensitivity radians,
// scaled by 4 to suit this estimator's 2.9° window.
constexpr float kSpread = 0.003f, kSpreadScale = 4.0f;
// Aimed by the eyes, the match window is wider (ours): the gaze is less exact
// than the head direction, about 2° after correction.
constexpr float kEyeWindow = 4.3f * kDegree;
// With passthrough, a gaze that lands on see-through room measures the
// nearest video within this angle instead (ours): about the tracker's
// remaining error.
constexpr float kEyeReach = 3.0f * kDegree;
// Measuring rate (ours). A still gaze on a still part of the picture learns
// nothing new from 60 measurements a second: once a whole probe cycle
// (+1, 0, -1, 0) has repeated, a measurement starts only every
// kSettledInterval. A repeat has its probe's last status and, if Ok, an angle
// within two candidate steps of the first of its run of repeats, so a depth
// that drifts slowly still ends the run (the angles are candidates: the half
// step only absorbs rounding; a step is 0.008 / accuracy radians, see
// candidateAngle()).
constexpr int kSettledRepeats = 4;
constexpr float kRepeatSteps = 2.5f, kCandidateStep = 0.008f;
constexpr double kSettledInterval = 1.0 / 15;
// Looking elsewhere (the target turned this far since the last measurement
// began), a measurement that does not repeat, a seek or a scene cut bring the
// full rate back at once.
constexpr float kSettledTurn = 0.5f * kDegree;
constexpr double kReportInterval = 2.0;  // seconds between --timing lines
// Behind the menu (ours): a point measured at most this often, only while
// the focus leaves the estimator idle, and without the scene-cut thumbnail
// (the patch alone costs the GPU about 0.1 ms); its distance kept this long.
// Ten points take half a second at this rate.
constexpr double kMenuInterval = 1.0 / 20;
constexpr double kMenuKept = 1.5;
// Tags of those measurements: this bit, the epoch above kMenuEpochShift
// bits, the point below.
constexpr uint64_t kMenuTag = uint64_t(1) << 63;
constexpr int kMenuEpochShift = 16;

Quat axisAngle(Vec3 axis, float angle) {
  const float s = std::sin(0.5f * angle);
  return {axis.x * s, axis.y * s, axis.z * s, std::cos(0.5f * angle)};
}

std::string meters(float m) {
  char buf[32];
  if (!std::isfinite(m)) return strings().focusStatus.far;
  std::snprintf(buf, sizeof(buf), m < 10 ? "%.2f m" : "%.0f m", m);
  return buf;
}

}  // namespace

bool Autofocus::init(bool timing) {
  timing_ = timing;
  ready_ = estimator_.init();
  if (!ready_) std::fprintf(stderr, "Autofocus: depth estimator unavailable\n");
  return ready_;
}

void Autofocus::startOver(bool newContent, const char* why) {
  ++generation_;
  if (newContent) estimator_.forgetVideo();
  controller_.clearProbes();
  reachAlpha_ = reachBeta_ = 0;
  for (Outcome& o : outcomes_) o.known = false;
  repeats_ = 0;
  ++menuEpoch_;  // its points' measurements under way are dropped
  for (MenuPoint& p : menuPoints_) p.at = -1;
  textAt_ = -1;
  if (!newContent) std::printf("Autofocus: new probes (%s)\n", why);
}

FocusOutput Autofocus::update(const FocusInput& in) {
  FocusOutput out;
  const FocusSettings& s = in.settings;
  const bool supported = stereoCorrectionSupported(in.format);
  const FocusMode mode = supported ? s.mode : FocusMode::Off;
  const bool automatic = mode == FocusMode::Automatic && ready_;

  // The analysed direction: the target with its offset, as seen (marker) and
  // through the zoom into the video's axes.
  auto offset = [&](float yaw) {
    return transformDir(rotation(axisAngle({0, 1, 0}, -yaw) *
                                 axisAngle({1, 0, 0}, s.pitchDeg * kDegree)),
                        normalize(in.target.direction));
  };
  // With emulated head translation the head looks from off the centre: the
  // measured direction is where its ray meets the (unit) sphere.
  const Mat4 toVideoAxes = transposedRotation(in.picture);
  const Vec3 origin = transformDir(toVideoAxes, in.motion);
  auto toVideo = [&](Vec3 d) {
    const Vec3 zoomed = d.z < 0 ? normalize(Vec3{d.x / in.zoom, d.y / in.zoom, d.z}) : d;
    const Vec3 ray = transformDir(toVideoAxes, transformDir(rotation(in.head), zoomed));
    return normalize(throughUnitSphere(origin, ray));
  };
  out.marker = transformDir(rotation(in.head), offset(s.yawDeg * kDegree));

  // A finished measurement: the focus's, or a point behind the menu's.
  DepthEstimate polled;
  const bool got = ready_ && estimator_.poll(polled);
  const bool forMenu = got && (polled.tag & kMenuTag) != 0;

  float distance = 0;
  if (mode == FocusMode::Manual) {
    distance = s.distanceCm / 100.0f;
  } else if (automatic) {
    char key[64];
    std::snprintf(key, sizeof(key), "|%d|%d|%d", static_cast<int>(in.format.projection),
                  static_cast<int>(in.format.stereo), s.baselineMm);
    const size_t length = in.video.size();
    const bool loading = in.texture == 0 && !in.drawer;
    // contentKey_ is the video, then the key: compared without joining them.
    if (contentKey_.compare(0, length, in.video) != 0 ||
        contentKey_.compare(length, std::string::npos, key) != 0) {
      contentKey_.assign(in.video).append(key);
      startOver(true, "new video, layout or baseline");
    } else if (!loading && lastPosition_ >= 0) {
      const double moved = in.position - lastPosition_;
      if (moved < -kSeekBack || moved > in.now - lastNow_ + kSeekJump) startOver(false, "seek");
    }
    lastPosition_ = loading ? -1 : in.position;
    lastNow_ = in.now;

    const DepthEstimate& e = polled;
    if (got && !forMenu && e.tag == generation_ && !loading) {
      if (e.sceneChange > kSceneCut) startOver(false, "scene cut");
      Outcome& last = outcomes_[requestPhase_ + 1];
      const bool repeat =
          last.known && e.status == last.status &&
          (e.status != DepthStatus::Ok ||
           std::abs(e.angle - last.angle) <= kRepeatSteps * kCandidateStep / requestAccuracy_);
      repeats_ = repeat ? std::min(repeats_ + 1, kSettledRepeats) : 0;
      if (!repeat) last = {true, e.status, e.angle};
      controller_.submit(e, requestPhase_);
      if (requestPhase_ == 0) reachAlpha_ = e.reachAlpha, reachBeta_ = e.reachBeta;
    }
    // The target in the video's axes; the length of the difference of unit
    // vectors is the angle between them, for small angles.
    const Vec3 aim = toVideo(offset(s.yawDeg * kDegree));
    const Vec3 turn = aim - requestAim_;
    if (dot(turn, turn) > kSettledTurn * kSettledTurn) repeats_ = 0;
    const bool settled = repeats_ >= kSettledRepeats;
    // Measuring as often as the last measurement allows (one in flight), or
    // every kSettledInterval while settled.
    if (!loading && in.headValid && in.target.usable &&
        (!settled || in.now - requestAt_ >= kSettledInterval)) {
      const int phase = controller_.phase();
      const float spread = kSpreadScale * kSpread * 100.0f / s.sensitivity;
      DepthRequest q;
      q.texture = in.texture;
      q.drawer = in.drawer;
      q.prepareRead = in.prepareRead;
      q.format = in.format;
      q.flip = in.flip;
      q.direction = toVideo(offset(s.yawDeg * kDegree + phase * spread));
      q.baseline = s.baselineMm / 1000.0f;
      q.accuracy = s.accuracy;
      if (in.target.eyes) q.window = kEyeWindow, q.reach = kEyeReach;
      q.seeThrough = in.seeThrough;
      q.held = controller_.held();
      q.tag = generation_;
      if (estimator_.request(q)) {
        requestPhase_ = phase;
        requestAccuracy_ = s.accuracy;
        requestAim_ = aim;
        requestAt_ = in.now;
        ++measurements_;
      }
    }
    if (timing_) report(in.now, settled);
    distance = controller_.advance(s, in.now, in.target.eyes);
    out.automatic = true;
    if (!in.target.eyes) reachAlpha_ = reachBeta_ = 0;
    // The marker shows where the centre probe measured: moved off the target
    // as far as its last measurement reached, back through the motion origin
    // and the zoom.
    if (reachAlpha_ != 0 || reachBeta_ != 0) {
      float alpha = 0, beta = 0;
      epipolarAngles(aim, alpha, beta);
      const Vec3 reached = epipolarDirection(alpha + reachAlpha_, beta + reachBeta_);
      const Mat4 head = rotation(in.head);
      Vec3 d = transformDir(transposedRotation(head),
                            transformDir(in.picture, normalize(reached - limitedMotion(origin))));
      if (d.z < 0) d = normalize(Vec3{d.x * in.zoom, d.y * in.zoom, d.z});
      out.marker = transformDir(head, d);
    }
  } else {
    reportAt_ = -1;
    frames_ = settledFrames_ = measurements_ = 0;
  }

  if (supported && ready_) out.nearestBehindMenu = behindMenu(in, forMenu ? &polled : nullptr, toVideo);

  float along = 1.0f;
  throughUnitSphere(origin, transformDir(toVideoAxes, out.marker), &along);
  if (distance > 0 && in.shown)
    out.correction = stereoCorrection(distance, s.baselineMm / 1000.0f, in.leftEye, in.rightEye,
                                      in.picture, in.viewerIpd, in.motion);
  else if (in.shown && length(in.motion) > 0 && in.format.projection != Projection::Flat)
    out.correction = motionCorrection(in.motion, in.picture);
  out.markerDistance = distance * along;
  if (textAt_ < 0 || in.now - textAt_ >= kTextInterval) {
    textAt_ = in.now;
    distanceText_ = distance > 0 ? meters(distance) : "";
  }
  out.distanceText = distanceText_;
  return out;
}

float Autofocus::behindMenu(const FocusInput& in, const DepthEstimate* e,
                           const std::function<Vec3(Vec3)>& toVideo) {
  const FocusSettings& s = in.settings;
  char key[64];
  std::snprintf(key, sizeof(key), "|%d|%d|%d", static_cast<int>(in.format.projection),
                static_cast<int>(in.format.stereo), s.baselineMm);
  const size_t points = in.behindMenu ? in.behindMenu->size() : 0;
  if (menuKey_.compare(0, in.video.size(), in.video) != 0 ||
      menuKey_.compare(in.video.size(), std::string::npos, key) != 0) {
    menuKey_.assign(in.video).append(key);
    ++menuEpoch_;
    menuPoints_.clear();
    menuNext_ = 0;
    estimator_.forgetVideo();  // its eyes' offset is learned anew (also in startOver())
  }
  if (menuPoints_.size() != points) menuPoints_.assign(points, MenuPoint{});
  if (points == 0) return 0;
  if (e && (e->tag & ~kMenuTag) >> kMenuEpochShift == menuEpoch_ && e->status == DepthStatus::Ok) {
    const size_t i = e->tag & ((uint64_t(1) << kMenuEpochShift) - 1);
    if (i < points) menuPoints_[i] = {e->distance, in.now};
  }
  const bool loading = in.texture == 0 && !in.drawer;
  if (in.shown && !loading && in.headValid &&
      (menuAskedAt_ < 0 || in.now - menuAskedAt_ >= kMenuInterval)) {
    const size_t i = menuNext_ % points;
    DepthRequest q;
    q.texture = in.texture;
    q.drawer = in.drawer;
    q.prepareRead = in.prepareRead;
    q.format = in.format;
    q.flip = in.flip;
    q.direction = toVideo((*in.behindMenu)[i]);
    q.baseline = s.baselineMm / 1000.0f;
    q.accuracy = s.accuracy;
    q.seeThrough = in.seeThrough;
    q.thumbnail = false;
    q.tag = kMenuTag | menuEpoch_ << kMenuEpochShift | i;
    if (estimator_.request(q)) {  // false while the focus's is under way
      menuNext_ = i + 1;
      menuAskedAt_ = in.now;
    }
  }
  float nearest = 0;
  for (const MenuPoint& p : menuPoints_)
    if (p.at >= 0 && in.now - p.at <= kMenuKept && std::isfinite(p.distance) && p.distance > 0)
      nearest = nearest > 0 ? std::min(nearest, p.distance) : p.distance;
  return nearest;
}

void Autofocus::report(double now, bool settled) {
  if (reportAt_ < 0) reportAt_ = now;
  ++frames_;
  if (settled) ++settledFrames_;
  if (now - reportAt_ < kReportInterval) return;
  std::printf("[focus] %.1f measurements/s, settled %.0f%% of frames\n",
              measurements_ / (now - reportAt_), 100.0 * settledFrames_ / frames_);
  reportAt_ = now;
  frames_ = settledFrames_ = measurements_ = 0;
}
