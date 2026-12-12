#include "Startup.h"

#include <Windows.h>

#include <OleAuto.h>
#include <sddl.h>
#include <taskschd.h>

#include <array>
#include <string>
#include <vector>

namespace {
constexpr wchar_t kRunKeyPath[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t kRunValueName[] = L"Hoverdock";
constexpr wchar_t kTaskName[] = L"Hoverdock";
constexpr wchar_t kSerializeKeyPath[] =
    L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Serialize";
constexpr wchar_t kStartupDelayValue[] = L"StartupDelayInMSec";
constexpr wchar_t kWaitForIdleStateValue[] = L"WaitForIdleState";
// Task Scheduler priority 4 = NORMAL_PRIORITY_CLASS + IoPriorityNormal +
// MEMORY_PRIORITY_NORMAL (5 is also NORMAL_PRIORITY_CLASS + IoPriorityNormal).
// The default (7) runs at BELOW_NORMAL + IoPriorityLow, which starves startup
// behind every normal-priority boot process.
constexpr int kInteractiveTaskPriority = 4;
constexpr int kMaxHealthyTaskPriority = 5;

std::wstring Quoted(const std::wstring& path) {
    return L"\"" + path + L"\"";
}

struct UserIdentity {
    std::wstring sid;
    std::wstring domainUser;
    std::wstring bareUser;

    [[nodiscard]] const std::wstring& Preferred() const noexcept {
        if (!sid.empty()) {
            return sid;
        }
        if (!domainUser.empty()) {
            return domainUser;
        }
        return bareUser;
    }

    [[nodiscard]] std::vector<std::wstring> Candidates() const {
        std::vector<std::wstring> out;
        auto appendUnique = [&out](const std::wstring& value) {
            if (value.empty()) {
                return;
            }
            for (const std::wstring& existing : out) {
                if (_wcsicmp(existing.c_str(), value.c_str()) == 0) {
                    return;
                }
            }
            out.push_back(value);
        };
        appendUnique(sid);
        appendUnique(domainUser);
        appendUnique(bareUser);
        return out;
    }

    [[nodiscard]] bool Matches(const wchar_t* userId) const noexcept {
        if (userId == nullptr || userId[0] == L'\0') {
            return false;
        }
        if (!sid.empty() && _wcsicmp(userId, sid.c_str()) == 0) {
            return true;
        }
        if (!domainUser.empty() && _wcsicmp(userId, domainUser.c_str()) == 0) {
            return true;
        }
        if (!bareUser.empty() && _wcsicmp(userId, bareUser.c_str()) == 0) {
            return true;
        }
        return false;
    }
};

UserIdentity CurrentUserIdentity() {
    UserIdentity identity;
    HANDLE token = nullptr;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token) != FALSE) {
        DWORD needed = 0;
        GetTokenInformation(token, TokenUser, nullptr, 0, &needed);
        if (needed > 0) {
            std::vector<BYTE> buffer(needed);
            if (GetTokenInformation(token, TokenUser, buffer.data(), needed, &needed) != FALSE) {
                const auto* user = reinterpret_cast<const TOKEN_USER*>(buffer.data());
                LPWSTR sidText = nullptr;
                if (ConvertSidToStringSidW(user->User.Sid, &sidText) != FALSE && sidText != nullptr) {
                    identity.sid.assign(sidText);
                    LocalFree(sidText);
                }
                wchar_t name[257]{};
                wchar_t domain[257]{};
                DWORD nameLen = static_cast<DWORD>(std::size(name));
                DWORD domainLen = static_cast<DWORD>(std::size(domain));
                SID_NAME_USE use = SidTypeUnknown;
                if (LookupAccountSidW(nullptr, user->User.Sid, name, &nameLen, domain, &domainLen,
                        &use) != FALSE && name[0] != L'\0') {
                    if (domain[0] != L'\0') {
                        identity.domainUser = std::wstring(domain) + L"\\" + name;
                    } else {
                        identity.bareUser.assign(name);
                    }
                }
            }
        }
        CloseHandle(token);
    }
    if (identity.Preferred().empty()) {
        wchar_t userName[257]{};
        DWORD userNameSize = static_cast<DWORD>(std::size(userName));
        if (GetUserNameW(userName, &userNameSize) != FALSE && userName[0] != L'\0') {
            identity.bareUser.assign(userName);
        }
    }
    return identity;
}

bool ReadRunCommand(std::wstring* command = nullptr) {
    if (command != nullptr) {
        command->clear();
    }
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKeyPath, 0, KEY_QUERY_VALUE, &key) != ERROR_SUCCESS) {
        return false;
    }
    wchar_t value[32768]{};
    DWORD byteCount = sizeof(value);
    DWORD type = 0;
    const LONG queried =
        RegQueryValueExW(key, kRunValueName, nullptr, &type, reinterpret_cast<BYTE*>(value),
            &byteCount);
    RegCloseKey(key);
    if (queried != ERROR_SUCCESS || type != REG_SZ || value[0] == L'\0') {
        return false;
    }
    if (command != nullptr) {
        command->assign(value);
    }
    return true;
}

bool RunValuePresent() {
    // Any value counts as enabled; SyncWithConfig repairs stale paths below.
    return ReadRunCommand();
}

bool WriteRunCommand(const std::wstring& command) {
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kRunKeyPath, 0, nullptr, 0, KEY_SET_VALUE, nullptr,
            &key, nullptr) != ERROR_SUCCESS) {
        return false;
    }
    const LONG written = RegSetValueExW(key, kRunValueName, 0, REG_SZ,
        reinterpret_cast<const BYTE*>(command.c_str()),
        static_cast<DWORD>((command.size() + 1U) * sizeof(wchar_t)));
    RegCloseKey(key);
    return written == ERROR_SUCCESS;
}

bool DeleteRunValue() {
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKeyPath, 0, KEY_SET_VALUE, &key) != ERROR_SUCCESS) {
        return true;  // No key: already disabled.
    }
    const LONG deleted = RegDeleteValueW(key, kRunValueName);
    RegCloseKey(key);
    return deleted == ERROR_SUCCESS || deleted == ERROR_FILE_NOT_FOUND;
}

// Windows 11 delays Run-key apps after logon via both StartupDelayInMSec (~10 s)
// and WaitForIdleState (which ignores StartupDelayInMSec=0 and holds Run apps
// for 10-30+ s until CPU/disk settle into idle). Because Hoverdock replaces the
// taskbar and unelevated Task Scheduler registration can be denied under UAC,
// zero both values when startup is enabled so the Run channel launches
// immediately at logon. Disabling startup leaves system values alone.
void DisableStartupDelay() {
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kSerializeKeyPath, 0, nullptr, 0,
            KEY_QUERY_VALUE | KEY_SET_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS) {
        return;
    }
    auto ensureZero = [key](const wchar_t* valueName) {
        DWORD existing = 1;
        DWORD size = sizeof(existing);
        DWORD type = 0;
        if (RegQueryValueExW(key, valueName, nullptr, &type,
                reinterpret_cast<BYTE*>(&existing), &size) == ERROR_SUCCESS &&
            type == REG_DWORD && existing == 0) {
            return;
        }
        constexpr DWORD kNoDelay = 0;
        static_cast<void>(RegSetValueExW(key, valueName, 0, REG_DWORD,
            reinterpret_cast<const BYTE*>(&kNoDelay), sizeof(kNoDelay)));
    };
    ensureZero(kStartupDelayValue);
    ensureZero(kWaitForIdleStateValue);
    RegCloseKey(key);
}

class TaskService {
public:
    TaskService() = default;
    TaskService(const TaskService&) = delete;
    TaskService& operator=(const TaskService&) = delete;

    ~TaskService() {
        if (m_folder != nullptr) {
            m_folder->Release();
        }
        if (m_service != nullptr) {
            m_service->Release();
        }
        if (m_ownedCom) {
            CoUninitialize();
        }
    }

    [[nodiscard]] bool Connected() const noexcept {
        return m_service != nullptr && m_folder != nullptr;
    }

    bool Connect() {
        if (Connected()) {
            return true;
        }
        // The dock's UI thread already runs STA COM, so this is usually
        // S_FALSE (already initialized): usable, but not owned.
        const HRESULT init = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        if (init == S_OK) {
            m_ownedCom = true;
        } else if (init == S_FALSE || init == RPC_E_CHANGED_MODE) {
            m_ownedCom = false;
        } else {
            return false;
        }

        ITaskService* service = nullptr;
        const HRESULT created = CoCreateInstance(CLSID_TaskScheduler, nullptr, CLSCTX_INPROC_SERVER,
            IID_ITaskService, reinterpret_cast<void**>(&service));
        if (FAILED(created) || service == nullptr) {
            CleanupCom();
            return false;
        }
        VARIANT empty{};
        VariantInit(&empty);
        const HRESULT connected = service->Connect(empty, empty, empty, empty);
        VariantClear(&empty);
        if (FAILED(connected)) {
            service->Release();
            CleanupCom();
            return false;
        }
        BSTR root = SysAllocString(L"\\");
        if (root == nullptr) {
            service->Release();
            CleanupCom();
            return false;
        }
        ITaskFolder* folder = nullptr;
        const HRESULT foldered = service->GetFolder(root, &folder);
        SysFreeString(root);
        if (FAILED(foldered) || folder == nullptr) {
            service->Release();
            CleanupCom();
            return false;
        }
        m_service = service;
        m_folder = folder;
        return true;
    }

    [[nodiscard]] ITaskService* Service() const noexcept {
        return m_service;
    }

    [[nodiscard]] ITaskFolder* Folder() const noexcept {
        return m_folder;
    }

private:
    void CleanupCom() noexcept {
        if (m_ownedCom) {
            CoUninitialize();
            m_ownedCom = false;
        }
    }

    ITaskService* m_service = nullptr;
    ITaskFolder* m_folder = nullptr;
    bool m_ownedCom = false;
};

bool TaskExists(bool requireHealthy = false, const std::wstring& expectedExePath = {},
    int* existingPriorityOut = nullptr) {
    if (existingPriorityOut != nullptr) {
        *existingPriorityOut = 0;
    }
    TaskService task;
    if (!task.Connect()) {
        return false;
    }
    BSTR name = SysAllocString(kTaskName);
    if (name == nullptr) {
        return false;
    }
    IRegisteredTask* registered = nullptr;
    const HRESULT got = task.Folder()->GetTask(name, &registered);
    SysFreeString(name);
    if (FAILED(got) || registered == nullptr) {
        return false;
    }
    bool ok = !requireHealthy;
    if (requireHealthy) {
        VARIANT_BOOL taskEnabled = VARIANT_FALSE;
        const bool enabledOk = SUCCEEDED(registered->get_Enabled(&taskEnabled)) &&
            taskEnabled == VARIANT_TRUE;
        ITaskDefinition* definition = nullptr;
        if (enabledOk && SUCCEEDED(registered->get_Definition(&definition)) &&
            definition != nullptr) {
            bool settingsOk = false;
            int foundPriority = 7;
            ITaskSettings* settings = nullptr;
            if (SUCCEEDED(definition->get_Settings(&settings)) && settings != nullptr) {
                VARIANT_BOOL disallow = VARIANT_TRUE;
                VARIANT_BOOL stop = VARIANT_TRUE;
                VARIANT_BOOL settingsEnabled = VARIANT_FALSE;
                int priority = 7;
                settingsOk = SUCCEEDED(settings->get_DisallowStartIfOnBatteries(&disallow)) &&
                    SUCCEEDED(settings->get_StopIfGoingOnBatteries(&stop)) &&
                    SUCCEEDED(settings->get_Enabled(&settingsEnabled)) &&
                    SUCCEEDED(settings->get_Priority(&priority)) &&
                    disallow == VARIANT_FALSE && stop == VARIANT_FALSE &&
                    settingsEnabled == VARIANT_TRUE && priority <= kMaxHealthyTaskPriority;
                foundPriority = priority;
                settings->Release();
            }

            bool triggerOk = false;
            const UserIdentity expectedUser = CurrentUserIdentity();
            ITriggerCollection* triggers = nullptr;
            if (settingsOk && SUCCEEDED(definition->get_Triggers(&triggers)) &&
                triggers != nullptr) {
                long count = 0;
                if (SUCCEEDED(triggers->get_Count(&count))) {
                    for (long i = 1; i <= count && !triggerOk; ++i) {
                        ITrigger* trigger = nullptr;
                        if (FAILED(triggers->get_Item(i, &trigger)) || trigger == nullptr) {
                            continue;
                        }
                        TASK_TRIGGER_TYPE2 type = TASK_TRIGGER_EVENT;
                        VARIANT_BOOL trigEnabled = VARIANT_FALSE;
                        if (SUCCEEDED(trigger->get_Type(&type)) && type == TASK_TRIGGER_LOGON &&
                            SUCCEEDED(trigger->get_Enabled(&trigEnabled)) &&
                            trigEnabled == VARIANT_TRUE) {
                            ILogonTrigger* logon = nullptr;
                            if (SUCCEEDED(trigger->QueryInterface(IID_ILogonTrigger,
                                    reinterpret_cast<void**>(&logon))) && logon != nullptr) {
                                BSTR delay = nullptr;
                                BSTR userId = nullptr;
                                static_cast<void>(logon->get_Delay(&delay));
                                static_cast<void>(logon->get_UserId(&userId));
                                const bool zeroDelay = delay == nullptr || delay[0] == L'\0' ||
                                    _wcsicmp(delay, L"PT0S") == 0;
                                const bool userMatches = expectedUser.Preferred().empty() ||
                                    expectedUser.Matches(userId);
                                triggerOk = zeroDelay && userMatches;
                                if (delay != nullptr) {
                                    SysFreeString(delay);
                                }
                                if (userId != nullptr) {
                                    SysFreeString(userId);
                                }
                                logon->Release();
                            }
                        }
                        trigger->Release();
                    }
                }
                triggers->Release();
            }

            bool actionOk = expectedExePath.empty();
            if (settingsOk && triggerOk && !actionOk) {
                IActionCollection* actions = nullptr;
                if (SUCCEEDED(definition->get_Actions(&actions)) && actions != nullptr) {
                    long count = 0;
                    if (SUCCEEDED(actions->get_Count(&count))) {
                        for (long i = 1; i <= count && !actionOk; ++i) {
                            IAction* action = nullptr;
                            if (FAILED(actions->get_Item(i, &action)) || action == nullptr) {
                                continue;
                            }
                            IExecAction* exec = nullptr;
                            if (SUCCEEDED(action->QueryInterface(IID_IExecAction,
                                    reinterpret_cast<void**>(&exec))) && exec != nullptr) {
                                BSTR path = nullptr;
                                if (SUCCEEDED(exec->get_Path(&path)) && path != nullptr) {
                                    actionOk = _wcsicmp(path, expectedExePath.c_str()) == 0;
                                    SysFreeString(path);
                                }
                                exec->Release();
                            }
                            action->Release();
                        }
                    }
                    actions->Release();
                }
            }

            ok = settingsOk && triggerOk && actionOk;
            if (ok && existingPriorityOut != nullptr) {
                *existingPriorityOut = foundPriority;
            }
            definition->Release();
        }
    }
    registered->Release();
    return ok;
}

bool DeleteLogonTask() {
    TaskService task;
    if (!task.Connect()) {
        return false;
    }
    BSTR name = SysAllocString(kTaskName);
    if (name == nullptr) {
        return false;
    }
    const HRESULT deleted = task.Folder()->DeleteTask(name, 0);
    SysFreeString(name);
    return deleted == S_OK || deleted == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
}

bool CreateLogonTask(const std::wstring& exePath, int* registeredPriorityOut = nullptr,
    HRESULT* lastErrorOut = nullptr) {
    if (registeredPriorityOut != nullptr) {
        *registeredPriorityOut = 0;
    }
    if (lastErrorOut != nullptr) {
        *lastErrorOut = E_FAIL;
    }
    if (exePath.empty()) {
        return false;
    }
    TaskService task;
    if (!task.Connect()) {
        return false;
    }

    ITaskDefinition* definition = nullptr;
    const HRESULT newTaskHr = task.Service()->NewTask(0, &definition);
    if (FAILED(newTaskHr) || definition == nullptr) {
        if (lastErrorOut != nullptr) {
            *lastErrorOut = newTaskHr;
        }
        return false;
    }
    bool ok = false;

    IRegistrationInfo* registration = nullptr;
    IPrincipal* principal = nullptr;
    ITaskSettings* settings = nullptr;
    ITriggerCollection* triggers = nullptr;
    ILogonTrigger* logon = nullptr;
    IActionCollection* actions = nullptr;
    IRegisteredTask* registered = nullptr;

    do {
        if (FAILED(definition->get_RegistrationInfo(&registration)) || registration == nullptr) {
            break;
        }
        BSTR author = SysAllocString(L"Hoverdock");
        BSTR description =
            SysAllocString(L"Launch Hoverdock at logon with no delay (fast startup).");
        if (author != nullptr) {
            static_cast<void>(registration->put_Author(author));
            SysFreeString(author);
        }
        if (description != nullptr) {
            static_cast<void>(registration->put_Description(description));
            SysFreeString(description);
        }

        if (FAILED(definition->get_Principal(&principal)) || principal == nullptr) {
            break;
        }
        const UserIdentity currentIdentity = CurrentUserIdentity();
        std::vector<std::wstring> userCandidates = currentIdentity.Candidates();
        if (userCandidates.empty()) {
            userCandidates.emplace_back();
        }
        static_cast<void>(principal->put_LogonType(TASK_LOGON_INTERACTIVE_TOKEN));
        static_cast<void>(principal->put_RunLevel(TASK_RUNLEVEL_LUA));

        if (FAILED(definition->get_Settings(&settings)) || settings == nullptr) {
            break;
        }
        static_cast<void>(settings->put_Enabled(VARIANT_TRUE));
        static_cast<void>(settings->put_AllowDemandStart(VARIANT_TRUE));
        static_cast<void>(settings->put_StartWhenAvailable(VARIANT_TRUE));
        static_cast<void>(settings->put_DisallowStartIfOnBatteries(VARIANT_FALSE));
        static_cast<void>(settings->put_StopIfGoingOnBatteries(VARIANT_FALSE));
        static_cast<void>(settings->put_RunOnlyIfIdle(VARIANT_FALSE));
        static_cast<void>(settings->put_RunOnlyIfNetworkAvailable(VARIANT_FALSE));
        static_cast<void>(settings->put_WakeToRun(VARIANT_FALSE));
        static_cast<void>(settings->put_Priority(kInteractiveTaskPriority));
        BSTR noLimit = SysAllocString(L"PT0S");
        if (noLimit != nullptr) {
            static_cast<void>(settings->put_ExecutionTimeLimit(noLimit));
            SysFreeString(noLimit);
        }
        static_cast<void>(settings->put_MultipleInstances(TASK_INSTANCES_IGNORE_NEW));

        if (FAILED(definition->get_Triggers(&triggers)) || triggers == nullptr) {
            break;
        }
        ITrigger* triggerBase = nullptr;
        if (FAILED(triggers->Create(TASK_TRIGGER_LOGON, &triggerBase)) || triggerBase == nullptr) {
            break;
        }
        const HRESULT queried =
            triggerBase->QueryInterface(IID_ILogonTrigger, reinterpret_cast<void**>(&logon));
        triggerBase->Release();
        triggerBase = nullptr;
        if (FAILED(queried) || logon == nullptr) {
            break;
        }
        BSTR triggerId = SysAllocString(L"HoverdockLogon");
        if (triggerId != nullptr) {
            static_cast<void>(logon->put_Id(triggerId));
            SysFreeString(triggerId);
        }
        // Zero delay: fire immediately at logon instead of joining the
        // delayed Startup-apps queue.
        BSTR delay = SysAllocString(L"PT0S");
        if (delay != nullptr) {
            static_cast<void>(logon->put_Delay(delay));
            SysFreeString(delay);
        }
        static_cast<void>(logon->put_Enabled(VARIANT_TRUE));

        if (FAILED(definition->get_Actions(&actions)) || actions == nullptr) {
            break;
        }
        IAction* actionBase = nullptr;
        if (FAILED(actions->Create(TASK_ACTION_EXEC, &actionBase)) || actionBase == nullptr) {
            break;
        }
        IExecAction* exec = nullptr;
        const HRESULT execQueried =
            actionBase->QueryInterface(IID_IExecAction, reinterpret_cast<void**>(&exec));
        actionBase->Release();
        actionBase = nullptr;
        if (FAILED(execQueried) || exec == nullptr) {
            break;
        }
        BSTR path = SysAllocString(exePath.c_str());
        if (path == nullptr) {
            exec->Release();
            break;
        }
        const HRESULT pathed = exec->put_Path(path);
        SysFreeString(path);
        if (FAILED(pathed)) {
            exec->Release();
            break;
        }
        const size_t separator = exePath.find_last_of(L"\\/");
        if (separator != std::wstring::npos && separator > 0) {
            std::wstring workingDir = exePath.substr(0, separator);
            BSTR work = SysAllocString(workingDir.c_str());
            if (work != nullptr) {
                static_cast<void>(exec->put_WorkingDirectory(work));
                SysFreeString(work);
            }
        }
        exec->Release();

        BSTR name = SysAllocString(kTaskName);
        if (name == nullptr) {
            break;
        }
        VARIANT user{};
        VariantInit(&user);
        VARIANT password{};
        VariantInit(&password);
        VARIANT sddl{};
        VariantInit(&sddl);
        constexpr std::array<int, 3> kPriorityFallbacks = {kInteractiveTaskPriority, 5, 7};
        HRESULT registeredResult = E_FAIL;
        int succeededPriority = 0;
        for (const int priority : kPriorityFallbacks) {
            static_cast<void>(settings->put_Priority(priority));
            for (const std::wstring& candidateUser : userCandidates) {
                if (!candidateUser.empty()) {
                    BSTR userBstr = SysAllocString(candidateUser.c_str());
                    if (userBstr != nullptr) {
                        static_cast<void>(principal->put_UserId(userBstr));
                        static_cast<void>(logon->put_UserId(userBstr));
                        SysFreeString(userBstr);
                    }
                }
                registeredResult = task.Folder()->RegisterTaskDefinition(name, definition,
                    TASK_CREATE_OR_UPDATE, user, password, TASK_LOGON_INTERACTIVE_TOKEN, sddl,
                    &registered);
                if (SUCCEEDED(registeredResult)) {
                    succeededPriority = priority;
                    break;
                }
                if (registered != nullptr) {
                    registered->Release();
                    registered = nullptr;
                }
            }
            if (SUCCEEDED(registeredResult)) {
                break;
            }
        }
        VariantClear(&user);
        VariantClear(&password);
        VariantClear(&sddl);
        SysFreeString(name);
        if (lastErrorOut != nullptr) {
            *lastErrorOut = registeredResult;
        }
        if (FAILED(registeredResult)) {
            break;
        }
        if (registeredPriorityOut != nullptr) {
            *registeredPriorityOut = succeededPriority;
        }
        ok = true;
    } while (false);

    if (registered != nullptr) {
        registered->Release();
    }
    if (actions != nullptr) {
        actions->Release();
    }
    if (logon != nullptr) {
        logon->Release();
    }
    if (triggers != nullptr) {
        triggers->Release();
    }
    if (settings != nullptr) {
        settings->Release();
    }
    if (principal != nullptr) {
        principal->Release();
    }
    if (registration != nullptr) {
        registration->Release();
    }
    definition->Release();
    return ok;
}

}  // namespace

std::wstring Startup::CurrentExecutablePath() {
    std::array<wchar_t, 32768> buffer{};
    const DWORD length =
        GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
    if (length == 0 || length >= buffer.size()) {
        return {};
    }
    return std::wstring(buffer.data(), length);
}

std::wstring Startup::StartupCommand() {
    const std::wstring exe = CurrentExecutablePath();
    if (exe.empty()) {
        return {};
    }
    return Quoted(exe);
}

bool Startup::SetEnabled(bool enabled) {
    if (!enabled) {
        const bool runGone = DeleteRunValue();
        const bool taskGone = DeleteLogonTask();
        // Task Scheduler may be unavailable (service disabled): the Run key
        // is the fallback, so success there is enough to report success.
        // When both channels are reachable, both must be cleared.
        if (RunValuePresent() || TaskExists()) {
            return runGone && taskGone;
        }
        return true;
    }

    const std::wstring command = StartupCommand();
    const std::wstring exe = CurrentExecutablePath();
    if (command.empty() || exe.empty()) {
        return false;
    }
    const bool runOk = WriteRunCommand(command);
    const bool taskOk = CreateLogonTask(exe);
    DisableStartupDelay();
    return runOk || taskOk;
}

StartupSyncResult Startup::SyncWithConfig(bool configEnabled) {
    StartupSyncResult result{};
    result.enabled = configEnabled;

    const std::wstring command = StartupCommand();
    const std::wstring exe = CurrentExecutablePath();
    if (command.empty() || exe.empty()) {
        return result;
    }

    std::wstring current;
    const bool hasRun = ReadRunCommand(&current);
    const bool runOk = hasRun && current == command;

    if (!configEnabled) {
        if (hasRun) {
            // The toggle is authoritative: a leftover installer/startup entry is
            // removed so "off" really means off.
            static_cast<void>(DeleteRunValue());
        }
        if (TaskExists()) {
            static_cast<void>(DeleteLogonTask());
        }
        return result;
    }

    result.runKeyOk = runOk || WriteRunCommand(command);
    DisableStartupDelay();

    int existingPriority = 0;
    // Fast path: Run already correct and the logon task exists with interactive
    // priority, battery launch, matching user/path, and zero delay.
    if (runOk && TaskExists(true, exe, &existingPriority)) {
        result.logonTaskOk = true;
        result.logonTaskPriority = existingPriority;
        result.logonTaskHr = S_OK;
        return result;
    }
    // Missing task, suboptimal priority, or moved exe: (re)create the task so
    // it points at this copy. TASK_CREATE_OR_UPDATE makes this idempotent.
    int registeredPriority = 0;
    HRESULT taskHr = E_FAIL;
    result.logonTaskOk = CreateLogonTask(exe, &registeredPriority, &taskHr);
    result.logonTaskPriority = registeredPriority;
    result.logonTaskHr = static_cast<long>(taskHr);
    return result;
}
