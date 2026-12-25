#pragma once

namespace prbench {

class MetricsTracker;

// L3/L4 benchmark-only fast-forward accelerator:
// While MetricsTracker::isFastForwarding() is true (skipRenderRemaining > 0):
//   - L3 (always active during FF, or forced via PRBENCH_FF_LEVEL=3):
//     bypasses Renderer::render (with periodic heartbeat render for DXVK/window health),
//     RagDollManager::update, and BfSound::update.
//   - L4 (default when PRBENCH_FF_LEVEL >= 4, active while skipRenderRemaining > kSettleFrames):
//     additionally bypasses purely visual per-frame updates (FrameInterp::*, Players::frameUpdate,
//     HudInfoLayer::update) and non-authoritative demo sim steps (GameClient::predictRemote,
//     Game::updateWorldCollision, Game::updateTriggerMgr, PhysicsNodeMgr::update, and throttled
//     ObjectMgr::updateObjects with destroyObjects + checkMessages still running every tick).
//     ObjectMgr::frameUpdates stays active because PR GrapplingHookContainer performs lifecycle
//     detach cleanup inside handleFrameUpdate. Transitions back to L3 for the final
//     kSettleFrames (15s @ 60Hz) before full-render warmup, then cleanly uninstalls all hooks.
class FastForward {
public:
    static void activate(MetricsTracker* metrics);
    static void deactivate();
    static bool isActive();
    static int level();
    static int skippedRenderCount();
};

} // namespace prbench
