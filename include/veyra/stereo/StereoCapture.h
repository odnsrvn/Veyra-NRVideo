#pragma once
// Veyra 3D fork (docs/STEREO_FORK.md). Converts every finished frame to stereo 3D and
// publishes it as full side-by-side for Sunshine's "veyra" capture backend:
//   shared textures VeyraStereoFrame0..2 (R8G8B8A8, 2*eyeWidth x eyeHeight; in 2D mode
//   eyeWidth x eyeHeight) and a shared
//   fence VeyraStereoFence whose value n is the last finished frame, in texture n % 3.
// The presenter's list only copies the frame (cheap); depth (Depth Anything V2 Small on
// ONNX Runtime + DirectML), stabilisation and the eye warp run on this class's own queue
// and worker thread, so presentation never waits for them.
#include "veyra/engine/PresentCapture.h"
#include <cstdint>
#include <memory>
#include <string>

namespace veyra::stereo {

struct StereoSettings {
    float strength=0.015f;    // total disparity range, fraction of eye width (comfortable: 0.01..0.03)
    float convergence=0.0f;   // added to the scene median depth; + brings the scene forward
    uint32_t eyeWidth=2560,eyeHeight=1440;
    uint32_t depthWidth=504,depthHeight=280; // must match the depth model's fixed input size
    uint32_t fps=30; // 3D output rate; frames in between are skipped, leaving the GPU to NR and decode // model input; multiples of 14
    bool swapEyes=false;
    uint32_t flatCount=0;     // regions kept on the screen plane (HUD, minimap)
    float flat[4][4]{};       // normalised x, y, w, h
    // 2D: no depth or eye warp; the finished picture passes straight through at eye size
    // (VEYRA_STEREO_2D=<fps> from --veyra2d: 3840x2160 at that rate, for flat 4K streaming).
    bool mode2d=false;
    // Reads stereo.ini beside the executable or in %LOCALAPPDATA%\Veyra; defaults otherwise.
    static StereoSettings load();
};

struct StereoStatus {
    bool active=false,failed=false;
    uint64_t frames=0,dropped=0;
    double gpuMs=0;           // depth + warp, smoothed
    std::wstring error;
};

class StereoCapture final : public engine::PresentCapture {
public:
    StereoCapture();
    ~StereoCapture() override;
    void start(const StereoSettings& settings);
    void stop();
    StereoStatus status() const;

    bool record(ID3D12GraphicsCommandList* list,const Frame& frame) override;
    void submitted(ID3D12Fence* fence,uint64_t value) override;
    void discarded() override;
    struct State;
private:
    std::shared_ptr<State> state_;
};

} // namespace veyra::stereo
