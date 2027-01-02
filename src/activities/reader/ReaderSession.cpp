#include "ReaderSession.h"

#include <algorithm>

namespace {
constexpr uint32_t MIN_DWELL_SECONDS = 2;
constexpr uint32_t MAX_DWELL_SECONDS = 1800;
// On-device stats: a page left open longer than this adds no reading time.
constexpr uint32_t STATS_IDLE_SECONDS = 180;
}  // namespace

uint16_t ReaderSession::clampProgress(const int progressBp) {
  return static_cast<uint16_t>(std::clamp(progressBp, 0, 10000));
}

void ReaderSession::noteTurn(const bool forward, const bool succeeded, const bool manual) {
  pendingForward = forward && succeeded;
  pendingManual = manual;
}

bool ReaderSession::takeManualPage(uint32_t& seconds) {
  if (!hasManualPage) return false;
  seconds = manualSeconds;
  hasManualPage = false;
  return true;
}

void ReaderSession::onRenderComplete(const uint32_t monotonicMs, const int64_t sessionEpoch, const bool epochFromChip,
                                     const int progressBp) {
  const uint16_t progress = clampProgress(progressBp);
  // Independent of the wall clock: on-device stats only need the monotonic dwell time.
  if (pendingForward && pendingManual && hasAnchor) {
    const uint32_t dwell = (monotonicMs - anchorMs) / 1000;
    if (dwell >= MIN_DWELL_SECONDS) {
      hasManualPage = true;
      manualSeconds = dwell <= STATS_IDLE_SECONDS ? dwell : 0;
    }
  }
  if (pendingForward && hasAnchor && anchorEpoch > 0) {
    const uint32_t elapsedSeconds = (monotonicMs - anchorMs) / 1000;
    if (elapsedSeconds >= MIN_DWELL_SECONDS) {
      const uint32_t contribution = std::min(elapsedSeconds, MAX_DWELL_SECONDS);
      if (duration == 0) {
        startEpoch = anchorEpoch;
        startChip = anchorChip;
        startProgress = anchorProgress;
        endProgress = anchorProgress;
      }
      duration += contribution;
      endProgress = std::max(endProgress, progress);
    }
  }

  anchorMs = monotonicMs;
  anchorEpoch = sessionEpoch;
  anchorChip = epochFromChip;
  anchorProgress = progress;
  hasAnchor = true;
  pendingForward = false;
}

void ReaderSession::reset() {
  anchorMs = 0;
  anchorEpoch = 0;
  startEpoch = 0;
  anchorChip = false;
  startChip = false;
  duration = 0;
  anchorProgress = 0;
  startProgress = 0;
  endProgress = 0;
  hasAnchor = false;
  pendingForward = false;
  pendingManual = false;
  hasManualPage = false;
  manualSeconds = 0;
}
