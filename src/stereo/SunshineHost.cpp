#include "SunshineHost.h"
#include "veyra/Log.h"
#include <filesystem>
#include <format>
#include <fstream>

namespace veyra::stereo {
namespace {
std::filesystem::path exeDir(){
    wchar_t path[32768]{};GetModuleFileNameW(nullptr,path,32768);return std::filesystem::path(path).parent_path();
}
// Sunshine's state (pairing, credentials, apps) lives in %LOCALAPPDATA%\Veyra\sunshine.
// The config is written once; the user's later changes in Sunshine's web UI are kept.
std::filesystem::path configFile(){
    const wchar_t* local=_wgetenv(L"LOCALAPPDATA");
    const auto dir=std::filesystem::path(local?local:L".")/L"Veyra"/L"sunshine";
    std::error_code ec;std::filesystem::create_directories(dir,ec);
    const auto file=dir/L"sunshine.conf";
    if(!std::filesystem::exists(file,ec)){
        std::ofstream out(file);
        out<<"# Written by Veyra 3D. capture = veyra streams Veyra's stereo output.\n"
             "capture = veyra\n"
             "sunshine_name = Veyra 3D\n"
             "# Vision Pro: HEVC Main (8-bit) only; AV1 and 10-bit failed to decode in Moonlight on the headset.\n"
             "av1_mode = 1\n"
             "hevc_mode = 2\n";
    }
    return file;
}
}

bool SunshineHost::running() const {return process_&&WaitForSingleObject(process_,0)==WAIT_TIMEOUT;}

bool SunshineHost::start(std::wstring& error){
    if(running())return true;
    stop();
    const auto dir=exeDir()/L"sunshine",exe=dir/L"sunshine.exe";
    if(!std::filesystem::exists(exe)){error=L"sunshine\\sunshine.exe not found beside Veyra";return false;}
    job_=CreateJobObjectW(nullptr,nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags=JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if(!job_||!SetInformationJobObject(job_,JobObjectExtendedLimitInformation,&limits,sizeof(limits))){
        error=L"could not create a job for Sunshine";stop();return false;
    }
    std::wstring command=L"\""+exe.wstring()+L"\" \""+configFile().wstring()+L"\"";
    STARTUPINFOW si{sizeof(si)};PROCESS_INFORMATION pi{};
    if(!CreateProcessW(exe.c_str(),command.data(),nullptr,nullptr,FALSE,CREATE_SUSPENDED|CREATE_NO_WINDOW,nullptr,dir.c_str(),&si,&pi)){
        error=L"could not start Sunshine (Win32 "+std::to_wstring(GetLastError())+L")";stop();return false;
    }
    if(!AssignProcessToJobObject(job_,pi.hProcess)){
        TerminateProcess(pi.hProcess,1);CloseHandle(pi.hThread);CloseHandle(pi.hProcess);
        error=L"could not attach Sunshine to Veyra's job";stop();return false;
    }
    ResumeThread(pi.hThread);CloseHandle(pi.hThread);process_=pi.hProcess;
    log::info("stereo",std::format("sunshine started pid={}",pi.dwProcessId));
    return true;
}

void SunshineHost::stop(){
    if(job_){TerminateJobObject(job_,0);CloseHandle(job_);job_=nullptr;}
    if(process_){WaitForSingleObject(process_,5000);CloseHandle(process_);process_=nullptr;}
}

} // namespace veyra::stereo
