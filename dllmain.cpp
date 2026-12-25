// GenshinCookingF9
// 从 ys_adv_addon 移植的独立注入 DLL：游戏前台按下快捷键（默认 F9）直接打开烹饪界面。
// 仅适配 CheckedImage 校验通过的 YuanShen 7.3.0 构建（固定偏移 + 代码字节校验）。
// 所有 IL2CPP 相关调用都在 GameUpdate Hook（游戏线程）内执行。

#include <Windows.h>
#include <process.h>

#include <atomic>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include "MinHook.h"
#include "CookingShortcut.h"

namespace {

// ============================ 配置 ============================
// 该构建中 IL2CPP 字符串查找与 GameObject 查找函数的 RVA
constexpr uintptr_t kFindStringRva = 0x3CDB0;
constexpr uintptr_t kFindGameObjectRva = 0x4CA590;
// GameUpdate：游戏主循环入口，用于在游戏线程上处理 F9 与页面操作
constexpr const char* kGameUpdatePattern =
    "E8 ? ? ? ? 48 8D 4C 24 ? 8B F8 FF 15 ? ? ? ? E8 ? ? ? ?";
// 日志文件名，生成在 DLL 所在目录
constexpr const wchar_t* kLogFileName = L"cooking-f9.log";
// 配置文件，DLL 同目录自动创建；CookKey 按 Win32 VK 码解析
constexpr const wchar_t* kConfigFileName = L"configcook.ini";
// 默认快捷键 VK_F9 = 120 (0x78)
constexpr int kDefaultCookKey = VK_F9;

struct Il2CppString {
    void* klass;
    void* monitor;
    int32_t length;
    wchar_t chars[32];
};

using FindStringFn = Il2CppString* (__stdcall*)(const char*);
using FindGameObjectFn = void* (__stdcall*)(Il2CppString*);
using GameUpdateFn = int (*)(__int64, const char*);

FindStringFn g_findString = nullptr;
FindGameObjectFn g_findGameObject = nullptr;
GameUpdateFn g_originalGameUpdate = nullptr;
HMODULE g_selfModule = nullptr;
std::atomic<bool> g_hookInstalled{ false };
// 烹饪快捷键（Win32 VK 码），由 configcook.ini 加载
int g_cookKey = kDefaultCookKey;
// 日志开关，默认关闭；仅 configcook.ini 中 EnableLog=1 时启用
bool g_enableLog = false;

// DLL 所在目录（带结尾反斜杠）；模块未就绪时返回空。
std::wstring ModuleDirectory() {
    wchar_t dllPath[MAX_PATH]{};
    if (!g_selfModule || !GetModuleFileNameW(g_selfModule, dllPath, MAX_PATH)) return {};
    if (wchar_t* lastSlash = wcsrchr(dllPath, L'\\'))
        *(lastSlash + 1) = L'\0';
    return dllPath;
}

// ============================ 日志 ============================
void Trace(const char* stage) {
    if (!g_enableLog) return;

    char line[256]{};
    SYSTEMTIME now{};
    GetLocalTime(&now);
    const int n = sprintf_s(line, "[Cooking-F9] %02u:%02u:%02u.%03u %s\r\n",
        static_cast<unsigned>(now.wHour), static_cast<unsigned>(now.wMinute),
        static_cast<unsigned>(now.wSecond), static_cast<unsigned>(now.wMilliseconds), stage);
    if (n <= 0) return;
    OutputDebugStringA(line);
    const std::wstring dir = ModuleDirectory();
    if (dir.empty()) return;
    const std::wstring path = dir + kLogFileName;

    HANDLE file = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return;
    DWORD written{};
    WriteFile(file, line, static_cast<DWORD>(n), &written, nullptr);
    CloseHandle(file);
}

// ============================ 配置 ============================
// 读取 CookKey：支持十进制与 0x 十六进制，非法值回退默认 F9。
int ParseCookKey(const std::wstring& path) {
    wchar_t value[32]{};
    GetPrivateProfileStringW(L"Configs", L"CookKey", L"120", value, _countof(value), path.c_str());
    const wchar_t* digits = value;
    int base = 10;
    if (digits[0] == L'0' && (digits[1] == L'x' || digits[1] == L'X')) {
        base = 16;
        digits += 2;
    }
    wchar_t* end = nullptr;
    const unsigned long vk = wcstoul(digits, &end, base);
    if (end == digits || vk < 1 || vk > 254) return kDefaultCookKey;
    return static_cast<int>(vk);
}

// 配置文件不存在时自动创建，然后加载快捷键与日志开关。
void LoadConfig() {
    const std::wstring dir = ModuleDirectory();
    if (dir.empty()) return;
    const std::wstring path = dir + kConfigFileName;

    const bool created = GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES;
    if (created) {
        WritePrivateProfileStringW(L"Configs", L"CookKey", L"120", path.c_str());
        WritePrivateProfileStringW(L"Configs", L"EnableLog", L"0", path.c_str());
    }
    g_cookKey = ParseCookKey(path);
    // 配置项缺失时默认关闭日志
    g_enableLog = GetPrivateProfileIntW(L"Configs", L"EnableLog", 0, path.c_str()) != 0;

    char line[96]{};
    sprintf_s(line, "%s, cook key VK 0x%02X",
        created ? "configcook.ini created" : "configcook.ini loaded",
        static_cast<unsigned>(g_cookKey));
    Trace(line);
}

// ============================ 构建校验 ============================
// 只认导出时检查过的 YuanShen 构建，不做其他版本的兜底。
const unsigned char* CheckedImage() {
    const auto base = reinterpret_cast<const unsigned char*>(GetModuleHandleW(L"YuanShen.exe"));
    if (!base || GetModuleHandleW(nullptr) != reinterpret_cast<HMODULE>(const_cast<unsigned char*>(base)))
        return nullptr;
    __try {
        const auto dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
        const auto nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
        if (nt->FileHeader.TimeDateStamp != 0x6b0fe040 || nt->OptionalHeader.SizeOfImage != 0x164be000)
            return nullptr;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
    return base;
}

// ============================ 特征码扫描 ============================
// 独立函数，避免 __try 与 std::vector 的析构展开冲突。
bool SafeMatch(const unsigned char* base, size_t size,
               const std::pair<unsigned char, bool>* pattern, size_t count,
               uintptr_t* result) {
    __try {
        for (size_t i = 0; i + count <= size; ++i) {
            bool match = true;
            for (size_t j = 0; j < count; ++j) {
                if (!pattern[j].second && base[i + j] != pattern[j].first) {
                    match = false;
                    break;
                }
            }
            if (match) {
                *result = reinterpret_cast<uintptr_t>(base + i);
                return true;
            }
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        // 跳过无效页
    }
    return false;
}

bool ParsePattern(const char* text, std::vector<std::pair<unsigned char, bool>>& pattern) {
    for (const char* p = text; *p;) {
        if (*p == ' ') { ++p; continue; }
        if (*p == '?') {
            pattern.emplace_back(0, true);
            ++p;
            if (*p == '?') ++p;
            continue;
        }
        if (!std::isxdigit(static_cast<unsigned char>(*p))) return false;
        unsigned value = 0;
        for (int digits = 0; digits < 2 && std::isxdigit(static_cast<unsigned char>(*p)); ++digits) {
            const char c = *p++;
            value <<= 4;
            value |= c >= '0' && c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10;
        }
        pattern.emplace_back(static_cast<unsigned char>(value), false);
    }
    return !pattern.empty();
}

uintptr_t ScanMainModule(const char* text) {
    std::vector<std::pair<unsigned char, bool>> pattern;
    if (!ParsePattern(text, pattern)) return 0;

    const auto* base = CheckedImage();
    if (!base) return 0;
    const auto dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);

    uintptr_t found = 0;
    if (!SafeMatch(base, nt->OptionalHeader.SizeOfImage, pattern.data(), pattern.size(), &found))
        return 0;
    return found;
}

// 解析 call/jmp 相对偏移（E8/E9 xx xx xx xx）
uintptr_t ResolveRelative(uintptr_t instruction) {
    int32_t rel = 0;
    std::memcpy(&rel, reinterpret_cast<const void*>(instruction + 1), sizeof rel);
    return instruction + 5 + rel;
}

// ============================ 烹饪 UI ============================
// YuanShen 7.3.0：炉灶交互分发器要求有活的场景对象，
// 因此使用页面上下文构造 + 正常页面队列，而不是字符串派发。
struct CookingUi {
    const unsigned char* base;

    bool supported() const {
        return base &&
            !std::memcmp(base + 0x1046BE0, "\x48\x89\x5c\x24\x08\x48\x89\x6c\x24\x10\x48\x89\x74\x24\x18\x57\x48\x83\xec\x30\x49\x8b", 22) &&
            !std::memcmp(base + 0x8F9F11A, "\x48\x8B\x05\x6F\xE7\x74\xFC\x48\x8B\x88\x80\x62\x00\x00", 14) &&
            !std::memcmp(base + 0xE9132B0, "\x48\x83\xEC\x28\x48\x89\xCA\x80\x3D\x82\xFC\xDC\xF6\x01\x74\x33\x48\x8B\x8A\x70\x01\x00\x00", 23) &&
            !std::memcmp(base + 0x46D8A0, "\x55\x41\x57\x41\x56\x41\x55\x41\x54\x56\x57\x53\x48\x83\xEC\x38", 16) &&
            !std::memcmp(base + 0x9586400, "\x80\x3D\x1C\x3B\x4A\xFC\x00\x0F\x84\x87\x02\x00\x00", 13) &&
            !std::memcmp(base + 0x9586694, "\xB9\x83\xD6\x01\x00\xE8\x02\x72\xEE\xF6\xC6\x05\x7E\x38\x4A\xFC\x01", 17) &&
            !std::memcmp(base + 0x95865C8, "\x48\x8B\x0D\xF9\x55\x20\xFC\xE8\xDC\x17\xEE\xF6", 12) &&
            !std::memcmp(base + 0x467DB0, "\x55\x41\x57\x41\x56\x41\x55\x41\x54\x56\x57\x53\x48\x83\xEC\x58", 16) &&
            !std::memcmp(base + 0x71BA100, "\x56\x57\x53\x48\x83\xEC\x20\x89\xD6\x48\x89\xCF\x80\x3D\x66\xAD", 16) &&
            !std::memcmp(base + 0x9567C00, "\x41\x57\x41\x56\x56\x57\x53\x48\x83\xEC\x30\x44\x89\xCF\x44\x89", 16);
    }

    static bool worldHudActive() {
        if (!g_findString || !g_findGameObject) return false;
        auto* name = g_findString("/Canvas/Pages/InLevelMainPage");
        return name && g_findGameObject(name);
    }

    // 在游戏线程读取最顶层页面。调用结束后不保留任何场景对象，
    // 也不能用缓存画布是否存在来推断焦点。
    CookingShortcut::Page currentPage() const {
        using Page = CookingShortcut::Page;
        using TopPage = const unsigned char* (*)(void*);
        const unsigned char* services{};
        std::memcpy(&services, base + 0x56ED890, sizeof services);
        if (!services) return Page::unavailable;
        void* manager{};
        std::memcpy(&manager, services + 0x6280, sizeof manager);
        if (!manager) return Page::unavailable;

        const auto* top = reinterpret_cast<TopPage>(base + 0xE9132B0)(manager);
        if (!top) return Page::other;
        void* type{};
        std::memcpy(&type, top, sizeof type);
        if (type && type == contextType()) return Page::cooking;
        const auto* name = pageName(top);
        if (!name || name->length <= 0 || name->length > 32) return Page::other;
        return CookingShortcut::classify({name->chars, static_cast<size_t>(name->length)});
    }

    static const Il2CppString* pageName(const unsigned char* context) {
        const unsigned char* descriptor{};
        std::memcpy(&descriptor, context + 128, sizeof descriptor);
        const Il2CppString* name{};
        if (descriptor) std::memcpy(&name, descriptor + 16, sizeof name);
        return name;
    }

    bool typesReady() const { return base[0x5A29F23] == 1; }

    void prepareTypes() const {
        // 与原生烹饪页面处理器的首次使用初始化一致。
        Trace("initializing cooking types");
        using Prepare = void (*)(unsigned);
        reinterpret_cast<Prepare>(base + 0x46D8A0)(0x1D683);
    }

    void* contextType() const {
        void* type{};
        std::memcpy(&type, base + 0x578BBC8, sizeof type);
        return type;
    }

    void* cookingType() const {
        static CookingShortcut::Types types;
        return types.resolve(*this);
    }

    void* namedType() const {
        using FindClass = void** (*)(void**, const char*, const char*, const char*);
        void* type{};
        reinterpret_cast<FindClass>(base + 0x1046BE0)(&type, "Assembly-CSharp.dll",
            "MoleMole", CookingShortcut::context);
        Trace(type ? "native and named types resolved" :
                     "native type resolved, name lookup unavailable");
        return type;
    }

    void* create(void* type) const {
        using NewObject = void* (*)(void*);
        void* obj = reinterpret_cast<NewObject>(base + 0x467DB0)(type);
        void* actual{};
        if (obj) std::memcpy(&actual, obj, sizeof actual);
        return actual == type ? obj : nullptr;
    }

    bool initialize(void* obj) const {
        using Constructor = void (*)(void*, int);
        reinterpret_cast<Constructor>(base + 0x71BA100)(obj, 0);
        const auto* name = pageName(static_cast<unsigned char*>(obj));
        void* expected{};
        std::memcpy(&expected, base + 0x59CBAD0, sizeof expected);
        return name && name == expected;
    }

    bool show(void* obj) const {
        using QueuePage = void* (*)(void*, void*, bool, int);
        return reinterpret_cast<QueuePage>(base + 0x9567C00)(nullptr, obj, true, 0) == obj;
    }
};

CookingShortcut::Result OpenCookingMenu() {
    using Result = CookingShortcut::Result;
    __try {
        if (!g_findString || !g_findGameObject) return Result::unavailable;
        CookingUi ui{CheckedImage()};
        if (!ui.supported()) return Result::unsupported;
        // 独立 DLL 没有外部 FOV 状态通知：见过世界 HUD 后即视为镜头活跃，
        // 保留原版在对话框/过场（HUD 隐藏）中仍能打开烹饪的行为。
        static bool worldSeen = false;
        worldSeen = worldSeen || ui.worldHudActive();
        return CookingShortcut::open(worldSeen, ui);
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        return Result::exception;
    }
}

bool CookingVisible() {
    __try {
        const CookingUi ui{CheckedImage()};
        return ui.supported() && ui.currentPage() == CookingShortcut::Page::cooking;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// ============================ Hook ============================
int HookGameUpdate(__int64 a1, const char* a2) {
    const int result = g_originalGameUpdate(a1, a2);

    // 只处理与 F9 相关的最小逻辑，其余交给游戏原逻辑。
    static CookingShortcut cooking;
    static bool firstUpdate = true;
    if (firstUpdate) {
        firstUpdate = false;
        Trace("game update ready");
    }

    const bool keyDown = (GetAsyncKeyState(g_cookKey) & 0x8000) != 0;
    if (keyDown || cooking.held) {
        HWND window = GetForegroundWindow();
        DWORD pid = 0;
        if (window) GetWindowThreadProcessId(window, &pid);
        const bool focused = pid == GetCurrentProcessId();
        const bool newPress = keyDown && !cooking.held;
        // 延迟可见性检查仅用于诊断，快速关闭不能把快捷键锁到最终检查。
        if (cooking.pressed(keyDown, focused, false, GetTickCount64())) {
            const auto status = OpenCookingMenu();
            Trace(CookingShortcut::describe(status));
            if (status == CookingShortcut::Result::queued) cooking.queued(GetTickCount64());
        } else if (newPress && focused) {
            Trace("cooldown");
        }
    }
    if (cooking.checksLeft && cooking.checkDue(GetTickCount64())) {
        if (CookingVisible()) {
            cooking.checksLeft = 0;
            Trace("CookingPage visible");
        } else if (!cooking.checksLeft) {
            Trace("CookingPage not detected after 3s");
        }
    }
    return result;
}

// ============================ 初始化 ============================
unsigned __stdcall InstallThread(void*) {
    // 先在 DLL 同目录创建/读取 configcook.ini，再安装 Hook。
    LoadConfig();

    // 构建不匹配时不做任何事，最多等待 30 秒（注入可能早于主模块信息就绪）。
    const unsigned char* base = CheckedImage();
    for (int i = 0; !base && i < 60; ++i) {
        Sleep(500);
        base = CheckedImage();
    }
    if (!base) {
        Trace("unsupported game build");
        return 0;
    }
    g_findString = reinterpret_cast<FindStringFn>(const_cast<unsigned char*>(base) + kFindStringRva);
    g_findGameObject = reinterpret_cast<FindGameObjectFn>(const_cast<unsigned char*>(base) + kFindGameObjectRva);

    // 注入过早时代码段可能尚未完全就绪，失败后重试。
    uintptr_t target = 0;
    for (int i = 0; !target && i < 60; ++i) {
        const uintptr_t call = ScanMainModule(kGameUpdatePattern);
        if (call) target = ResolveRelative(call);
        if (!target) Sleep(1000);
    }
    if (!target) {
        Trace("GameUpdate not found");
        return 0;
    }

    if (MH_Initialize() != MH_OK) {
        Trace("MH_Initialize failed");
        return 0;
    }
    if (MH_CreateHook(reinterpret_cast<LPVOID>(target),
                      reinterpret_cast<LPVOID>(&HookGameUpdate),
                      reinterpret_cast<LPVOID*>(&g_originalGameUpdate)) != MH_OK) {
        Trace("MH_CreateHook failed");
        MH_Uninitialize();
        return 0;
    }
    if (MH_EnableHook(reinterpret_cast<LPVOID>(target)) != MH_OK) {
        Trace("MH_EnableHook failed");
        MH_RemoveHook(reinterpret_cast<LPVOID>(target));
        MH_Uninitialize();
        return 0;
    }
    g_hookInstalled = true;
    Trace("GameUpdate hook installed");
    return 0;
}

}  // namespace

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID reserved) {
    switch (reason) {
    case DLL_PROCESS_ATTACH: {
        DisableThreadLibraryCalls(module);
        g_selfModule = module;

        // 只注入原神进程，其他进程直接返回。
        if (!GetModuleHandleW(L"YuanShen.exe"))
            return TRUE;

        // 在独立线程安装 Hook，避免占用加载器锁
        const uintptr_t thread = _beginthreadex(nullptr, 0, InstallThread, nullptr, 0, nullptr);
        if (thread != 0)
            CloseHandle(reinterpret_cast<HANDLE>(thread));
        else
            Trace("create init thread failed");
        break;
    }
    case DLL_PROCESS_DETACH:
        // 进程退出时不卸载（reserved 非空），手动 FreeLibrary 时清理 Hook
        if (reserved == nullptr && g_hookInstalled.exchange(false)) {
            MH_DisableHook(MH_ALL_HOOKS);
            MH_RemoveHook(MH_ALL_HOOKS);
            MH_Uninitialize();
            Trace("hook removed");
        }
        break;
    default:
        break;
    }
    return TRUE;
}
