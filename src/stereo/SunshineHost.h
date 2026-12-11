#pragma once
// Runs the bundled Sunshine (sunshine\sunshine.exe beside Veyra) as a child process in a
// kill-on-close job: it can never outlive Veyra or keep stale handles to Veyra's frames.
#include <windows.h>
#include <string>

namespace veyra::stereo {

class SunshineHost {
public:
    ~SunshineHost(){stop();}
    bool start(std::wstring& error);
    void stop();
    bool running() const;
private:
    HANDLE job_=nullptr,process_=nullptr;
};

} // namespace veyra::stereo
