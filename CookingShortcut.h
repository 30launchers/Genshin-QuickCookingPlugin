#pragma once
#include <cstdint>
#include <string_view>

// F9 打开烹饪界面的纯逻辑：按键去抖、页面分类与页面上下文构造流程。
struct CookingShortcut {
    bool held = false;
    std::uint64_t nextAllowed = 0;

    // 焦点切换期间按住的键必须先松开，才允许打开页面。
    bool pressed(bool down, bool focused, bool blocked, std::uint64_t now) {
        const bool rising = down && !held;
        held = down;
        if (!rising || !focused || blocked || now < nextAllowed) return false;
        nextAllowed = now + 750;
        return true;
    }

    enum class Page { unavailable, world, cooking, cookingQte, synthesis, other };
    static Page classify(std::wstring_view name) {
        if (name == L"InLevelMainPage") return Page::world;
        if (name == L"CookingPage") return Page::cooking;
        if (name == L"CookingQTEPage" || name == L"CookingQtePage") return Page::cookingQte;
        if (name == L"SynthesisPage") return Page::synthesis;
        return Page::other;
    }

    static constexpr auto context = "CookingPageContext";

    enum class Result {
        notInWorld, alreadyCooking, cookingQte, synthesis, missingClass, typeMismatch, allocationFailed, initFailed, rejected, queued,
        unsupported, unavailable, exception
    };

    // 只在 UI 线程调用。仅记住初始化成功；类型对象与原生交互处理器的
    // 初始化标记都归游戏所有。
    struct Types {
        bool prepared = false;
        template<class UI>
        void* resolve(UI& ui) {
            if (!prepared && !ui.typesReady()) ui.prepareTypes();
            auto type = ui.contextType();
            prepared = type != nullptr;
            return type;
        }
    };

    // 烹饪不走合成用的字符串派发，只请求一个 UI 页面；
    // 页面派发后上下文由游戏接管。
    template<class UI>
    static Result open(bool cameraActive, UI& ui) {
        // 关闭的菜单可能仍留在场景里，只有最顶层页面才是当前页面。
        switch (ui.currentPage()) {
        case Page::unavailable: return Result::unavailable;
        case Page::cooking: return Result::alreadyCooking;
        case Page::cookingQte: return Result::cookingQte;
        case Page::synthesis: return Result::synthesis;
        case Page::world: break;
        case Page::other:
            if (!cameraActive && !ui.worldHudActive()) return Result::notInWorld;
            break;
        }
        auto type = ui.cookingType();
        if (!type) return Result::missingClass;
        auto byName = ui.namedType();
        if (byName && byName != type) return Result::typeMismatch;
        auto instance = ui.create(type);
        if (!instance) return Result::allocationFailed;
        if (!ui.initialize(instance)) return Result::initFailed;
        return ui.show(instance) ? Result::queued : Result::rejected;
    }

    static const char* describe(Result r) {
        switch (r) {
        case Result::notInWorld: return "no world HUD or active camera";
        case Result::alreadyCooking: return "current page is CookingPage";
        case Result::cookingQte: return "current page is CookingQTEPage";
        case Result::synthesis: return "current page is SynthesisPage";
        case Result::missingClass: return "CookingPageContext missing after native initialization";
        case Result::typeMismatch: return "CookingPageContext type mismatch";
        case Result::allocationFailed: return "context allocation failed";
        case Result::initFailed: return "context initialization failed";
        case Result::rejected: return "page request rejected";
        case Result::queued: return "page queued";
        case Result::unsupported: return "unsupported game build";
        case Result::unavailable: return "UI lookup unavailable";
        default: return "native UI exception";
        }
    }

    // 入队不代表页面已可见，只做三次延迟检查（仅用于诊断）。
    std::uint64_t requestedAt = 0;
    unsigned checksLeft = 0;
    void queued(std::uint64_t now) {
        requestedAt = now;
        checksLeft = 3;
    }
    bool checkDue(std::uint64_t now) {
        if (!checksLeft) return false;
        const auto delay = checksLeft == 3 ? 350u : checksLeft == 2 ? 1000u : 3000u;
        if (now - requestedAt < delay) return false;
        --checksLeft;
        return true;
    }
};
