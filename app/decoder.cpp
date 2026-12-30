#include "decoder.h"

#include <aclapi.h>
#include <sddl.h>
#include <userenv.h>

#include <algorithm>
#include <vector>

namespace {

constexpr SIZE_T kDecoderMemoryLimit = SIZE_T(2) << 30;
constexpr ULONGLONG kCallLimitMs = 60'000;
constexpr wchar_t kSandboxName[] = L"coverslip.decoder";

struct SidFree {
    void operator()(PSID s) const { FreeSid(s); }
};

std::wstring programFile(const wchar_t* name) {
    std::wstring path(32768, L'\0');
    path.resize(GetModuleFileNameW(nullptr, path.data(), DWORD(path.size())));
    path.resize(path.find_last_of(L'\\') + 1);
    return path + name;
}

// App containers may read Program Files, but not a folder a ZIP was unpacked to. Lets them read the decoder's own
// files. True if that changed anything.
bool letSandboxRead() {
    PSID everyContainer = nullptr;
    if (!ConvertStringSidToSidW(L"S-1-15-2-1", &everyContainer)) return false;
    EXPLICIT_ACCESSW access{GENERIC_READ | GENERIC_EXECUTE, GRANT_ACCESS, NO_INHERITANCE, {}};
    access.Trustee.TrusteeForm = TRUSTEE_IS_SID;
    access.Trustee.ptstrName = static_cast<LPWSTR>(everyContainer);
    bool changed = false;
    for (const wchar_t* name : {L"coverslip-decoder.exe", L"pic.dll", L"vcruntime140.dll"}) {
        std::wstring path = programFile(name);
        PACL before = nullptr, after = nullptr;
        PSECURITY_DESCRIPTOR descriptor = nullptr;
        if (GetNamedSecurityInfoW(path.c_str(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, &before,
                                  nullptr, &descriptor))
            continue;
        ACCESS_MASK allowed = 0;
        TRUSTEEW trustee = access.Trustee;
        if (!GetEffectiveRightsFromAclW(before, &trustee, &allowed) &&
            (allowed & FILE_GENERIC_EXECUTE) != FILE_GENERIC_EXECUTE && !SetEntriesInAclW(1, &access, before, &after) &&
            !SetNamedSecurityInfoW(path.data(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, after, nullptr))
            changed = true;
        LocalFree(after);
        LocalFree(descriptor);
    }
    LocalFree(everyContainer);
    return changed;
}

bool makePipe(UniqueHandle& read, UniqueHandle& write, bool childReads) {
    HANDLE r = nullptr, w = nullptr;
    if (!CreatePipe(&r, &w, nullptr, 0)) return false;
    read.reset(r);
    write.reset(w);
    return SetHandleInformation(childReads ? r : w, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
}

}  // namespace

void Decoder::stop() {
    requests_.reset();
    replies_.reset();
    std::lock_guard lock(mutex_);
    job_.reset();  // kill-on-close ends the process
    process_.reset();
}

bool Decoder::start() {
    stop();

    // CreateProcess refuses an app container without a registered per-user profile.
    PSID rawSid = nullptr;
    HRESULT hr = DeriveAppContainerSidFromAppContainerName(kSandboxName, &rawSid);
    if (FAILED(hr)) return false;
    std::unique_ptr<void, SidFree> sid(rawSid);
    SECURITY_CAPABILITIES noCapabilities{rawSid, nullptr, 0, 0};

    UniqueHandle childIn, childOut;
    if (!makePipe(childIn, requests_, true) || !makePipe(replies_, childOut, false)) return false;

    UniqueHandle job(CreateJobObjectW(nullptr, nullptr));
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags =
        JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_ACTIVE_PROCESS | JOB_OBJECT_LIMIT_PROCESS_MEMORY;
    limits.BasicLimitInformation.ActiveProcessLimit = 1;
    limits.ProcessMemoryLimit = kDecoderMemoryLimit;
    JOBOBJECT_BASIC_UI_RESTRICTIONS noDesktop{JOB_OBJECT_UILIMIT_ALL};  // an app container may still read the clipboard
    if (!job || !SetInformationJobObject(job.get(), JobObjectExtendedLimitInformation, &limits, sizeof limits) ||
        !SetInformationJobObject(job.get(), JobObjectBasicUIRestrictions, &noDesktop, sizeof noDesktop))
        return false;

    HANDLE inherit[] = {childIn.get(), childOut.get()};
    HANDLE jobs[] = {job.get()};
    DWORD childPolicy = PROCESS_CREATION_CHILD_PROCESS_RESTRICTED;
    DWORD64 mitigations = PROCESS_CREATION_MITIGATION_POLICY_PROHIBIT_DYNAMIC_CODE_ALWAYS_ON |
                          PROCESS_CREATION_MITIGATION_POLICY_EXTENSION_POINT_DISABLE_ALWAYS_ON |
                          PROCESS_CREATION_MITIGATION_POLICY_IMAGE_LOAD_NO_REMOTE_ALWAYS_ON |
                          PROCESS_CREATION_MITIGATION_POLICY_IMAGE_LOAD_NO_LOW_LABEL_ALWAYS_ON;

    SIZE_T size = 0;
    InitializeProcThreadAttributeList(nullptr, 5, 0, &size);
    std::vector<std::byte> storage(size);
    auto* attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
    if (!InitializeProcThreadAttributeList(attributes, 5, 0, &size)) return false;
    auto set = [&](DWORD_PTR key, void* value, SIZE_T bytes) {
        return UpdateProcThreadAttribute(attributes, 0, key, value, bytes, nullptr, nullptr);
    };
    bool ok = set(PROC_THREAD_ATTRIBUTE_SECURITY_CAPABILITIES, &noCapabilities, sizeof noCapabilities) &&
              set(PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit, sizeof inherit) &&
              set(PROC_THREAD_ATTRIBUTE_JOB_LIST, jobs, sizeof jobs) &&
              set(PROC_THREAD_ATTRIBUTE_CHILD_PROCESS_POLICY, &childPolicy, sizeof childPolicy) &&
              set(PROC_THREAD_ATTRIBUTE_MITIGATION_POLICY, &mitigations, sizeof mitigations);

    PROCESS_INFORMATION info{};
    auto launch = [&] {
        const std::wstring exe = programFile(L"coverslip-decoder.exe");
        std::wstring command = L"\"" + exe + L"\" " + std::to_wstring(reinterpret_cast<uintptr_t>(childIn.get())) +
                               L" " + std::to_wstring(reinterpret_cast<uintptr_t>(childOut.get()));
        STARTUPINFOEXW startup{};
        startup.StartupInfo.cb = sizeof startup;
        startup.lpAttributeList = attributes;
        return CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, TRUE,
                              EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW, nullptr, nullptr, &startup.StartupInfo,
                              &info) != 0;
    };
    if (ok) {
        // Inherited: a decoder that can't load its DLLs has to exit, not wait behind an error message.
        SetErrorMode(SEM_FAILCRITICALERRORS);
        ok = launch();
        if (!ok && GetLastError() == ERROR_FILE_NOT_FOUND) {  // first run: no profile yet
            PSID created = nullptr;
            hr = CreateAppContainerProfile(kSandboxName, L"Coverslip decoder", L"Opens images without access to your files",
                                           nullptr, 0, &created);
            if (created) FreeSid(created);
            ok = SUCCEEDED(hr) && launch();
        }
    }
    DeleteProcThreadAttributeList(attributes);
    if (!ok) return false;
    CloseHandle(info.hThread);
    process_.reset(info.hProcess);
    std::lock_guard lock(mutex_);
    job_ = std::move(job);
    return true;
}

Reply Decoder::call(Request request, HANDLE local, DWORD access) {
    if (!process_ && !start()) return {Status::Crashed};
    if (!limit_) {
        limit_.reset(CreateThreadpoolTimer(
            [](PTP_CALLBACK_INSTANCE, void* self, PTP_TIMER) { static_cast<Decoder*>(self)->interrupt(kCallLimitMs); },
            this, nullptr));
    }
    {
        std::lock_guard lock(mutex_);
        if (abandoned_) return {Status::Crashed};
        interrupted_ = false;
        callSince_ = GetTickCount64();
    }
    struct CallEnd {
        Decoder& decoder;
        ~CallEnd() {
            if (decoder.limit_) SetThreadpoolTimer(decoder.limit_.get(), nullptr, 0, 0);
            std::lock_guard lock(decoder.mutex_);
            decoder.callSince_ = 0;
        }
    } callEnd{*this};
    if (limit_) {
        LARGE_INTEGER due;
        due.QuadPart = -LONGLONG(kCallLimitMs + 100) * 10'000;  // relative, in 100 ns
        FILETIME time{due.LowPart, DWORD(due.HighPart)};
        SetThreadpoolTimer(limit_.get(), &time, 0, 1000);
    }
    HANDLE remote = nullptr;
    DWORD n = 0;
    Reply reply{};
    if (local && !DuplicateHandle(GetCurrentProcess(), local, process_.get(), &remote, access, FALSE, 0)) {
        stop();
        return {Status::Crashed};
    }
    request.handle = reinterpret_cast<uint64_t>(remote);
    if (!WriteFile(requests_.get(), &request, sizeof request, &n, nullptr) ||
        !ReadFile(replies_.get(), &reply, sizeof reply, &n, nullptr) || n != sizeof reply ||
        reply.status > Status::Crashed) {
        stop();
        return {Status::Crashed};
    }
    return reply;
}

void Decoder::interrupt(ULONGLONG milliseconds) {
    std::lock_guard lock(mutex_);
    if (!callSince_ || GetTickCount64() - callSince_ < milliseconds) return;
    interrupted_ = true;
    if (job_) TerminateJobObject(job_.get(), 1);
}

void Decoder::abandon() {
    std::lock_guard lock(mutex_);
    abandoned_ = interrupted_ = true;
    if (job_) TerminateJobObject(job_.get(), 1);
}

void TimerCloser::operator()(PTP_TIMER timer) const {
    SetThreadpoolTimer(timer, nullptr, 0, 0);
    WaitForThreadpoolTimerCallbacks(timer, TRUE);
    CloseThreadpoolTimer(timer);
}

Reply Decoder::open(const std::wstring& path, SIZE box) {
    WIN32_FILE_ATTRIBUTE_DATA info{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &info)) return {Status::Io};
    const uint64_t size = uint64_t(info.nFileSizeHigh) << 32 | info.nFileSizeLow;
    // A virus scanner or browser may still have a new file open for writing, which is fine if it's only copied.
    const DWORD share = FILE_SHARE_READ | FILE_SHARE_DELETE | (size <= kCopyFileBytes ? FILE_SHARE_WRITE : 0);
    UniqueHandle file(CreateFileW(path.c_str(), GENERIC_READ, share, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
                                  nullptr));
    if (file.get() == INVALID_HANDLE_VALUE) return {Status::Io};
    const bool reused = process_ != nullptr;
    const Request request{Op::Open, uint32_t(box.cx), uint32_t(box.cy)};
    Reply reply = call(request, file.get(), FILE_GENERIC_READ);
    // The process may have died since the last file. A file that kills a fresh one isn't tried again.
    if (reply.status == Status::Crashed && reused && !interrupted_) reply = call(request, file.get(), FILE_GENERIC_READ);
    // Or it can never start here yet. Checked only after a failure, to keep starting fast.
    if (reply.status == Status::Crashed && !interrupted_) {
        static const bool allowedNow = letSandboxRead();
        if (allowedNow) reply = call(request, file.get(), FILE_GENERIC_READ);
    }
    if (reply.status == Status::Ok && (!reply.width || !reply.height)) return {Status::Malformed};
    if (reply.status == Status::Ok && std::max(reply.width, reply.height) > kMaxSide) return {Status::TooLarge};
    return reply;
}

Reply Decoder::render(uint32_t width, uint32_t height, Region source, bool draft, Pixels& out,
                      uint32_t background) {
    const uint64_t bytes = uint64_t(width) * height * 4;
    if (!bytes || bytes > MAXDWORD) return {Status::TooLarge};
    UniqueHandle section(CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, DWORD(bytes), nullptr));
    if (!section) return {Status::TooLarge};
    Request request{Op::Render, width, height, draft};
    request.source = source;
    request.background = background;
    Reply reply = call(request, section.get(), FILE_MAP_WRITE);
    if (reply.status != Status::Ok) return reply;
    out.data.reset(MapViewOfFile(section.get(), FILE_MAP_READ, 0, 0, size_t(bytes)));
    if (!out.data) return {Status::TooLarge};
    out.width = width;
    out.height = height;
    return reply;
}

Reply Decoder::edit(const Edit& edit) {
    Request request{Op::Edit};
    request.edit = edit;
    return call(request);
}

Reply Decoder::save(HANDLE file, Region source, SaveFormat format, uint32_t quality) {
    Request request{Op::Save};
    request.source = source;
    request.format = format;
    request.quality = quality;
    return call(request, file, FILE_GENERIC_WRITE);
}
