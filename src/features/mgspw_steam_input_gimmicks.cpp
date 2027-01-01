#include "stdafx.h"
#include "common.hpp"
#include "helper.hpp"
#include "logging.hpp"
#include "mgspw_steam_input_gimmicks.hpp"
#include "isteamdualsense.h"
#include <atomic>

namespace
{
    constexpr uintptr_t kHudWeaponIdOffset = 0xF8;
    constexpr uintptr_t kHudMagazineCountOffset = 0xF0;
    constexpr uintptr_t kHudRipRelativeOffset = 0x22;
    constexpr uint32_t kHudRipDispOffset = 3;
    constexpr uint32_t kHudRipInstructionLength = 7;

    constexpr uint32_t kGameStateRipDispOffset = 2;
    constexpr uint32_t kGameStateRipInstructionLength = 6;
    constexpr uint32_t kGameStateControllable = 0x2000;

    constexpr int kAimUpdateActiveTickParam = 128;
    constexpr uintptr_t kAimSubTypeOffset = 134;
    constexpr uintptr_t kAimCooldownOffset = 352;
    constexpr uintptr_t kPlayerFlagsE0Offset = 0xE0;
    constexpr uint64_t kPlayerWeaponBusyBitMask = 0x80000000000000ULL;

    constexpr uint8_t kAimSubTypeReady = 3;
    constexpr uint8_t kAimSubTypeShooting = 4;
    constexpr uint64_t kAimActiveTimeoutMs = 100;

    constexpr DWORD kSteamPollIntervalMs = 500;
    constexpr DWORD kTriggerPollIntervalMs = 50;
    constexpr size_t kMaxSteamControllers = 16;
    constexpr uint16_t kInvalidWeaponId = 0xFFFF;

    constexpr uint8_t kDefaultTriggerStartPosition = 2;
    constexpr uint8_t kDefaultTriggerEndPosition = 5;
    constexpr uint8_t kDefaultTriggerStrength = 6;
    constexpr uint8_t kAutoTriggerStartPosition = 5;

    constexpr uintptr_t kPlayerIsRemoteFlagOffset = 0x11B8;
    constexpr uint8_t kPlayerIsRemoteFlagMask = 0x01;

    uint8_t **g_hudPointer = nullptr;
    uint32_t *g_gameStatePointer = nullptr;
    SafetyHookInline g_aimUpdateHook{};

    using GetInputFunction = void *(*)();
    using InitFunction = bool (*)(void *, bool);
    using RunFrameFunction = void (*)(void *, bool);
    using GetConnectedControllersFunction = int (*)(void *, uint64_t *);
    using SetDualSenseTriggerEffectFunction = void (*)(void *, uint64_t, const ScePadTriggerEffectParam *);

    std::atomic<uint64_t> g_lastAimTickMs{0};
    std::atomic<uint8_t> g_aimSubType{0};
    std::atomic<bool> g_isWeaponBusy{false};

    template <typename T>
    T ReadHudField(uintptr_t offset, T fallback)
    {
        __try
        {
            if (!g_hudPointer || !*g_hudPointer)
            {
                return fallback;
            }

            return *reinterpret_cast<const T *>(*g_hudPointer + offset);
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return fallback;
        }
    }

    uint16_t GetCurrentWeaponId()
    {
        return ReadHudField<uint16_t>(kHudWeaponIdOffset, 0);
    }

    int16_t GetMagazineCount()
    {
        return ReadHudField<int16_t>(kHudMagazineCountOffset, -1);
    }

    bool IsCharacterControllable()
    {
        __try
        {
            return g_gameStatePointer && (*g_gameStatePointer & kGameStateControllable) != 0;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return false;
        }
    }

    bool IsAimActive()
    {
        return (GetTickCount64() - g_lastAimTickMs.load(std::memory_order_relaxed)) < kAimActiveTimeoutMs;
    }

    bool IsGunFirable()
    {
        return IsAimActive() && g_aimSubType.load(std::memory_order_relaxed) == kAimSubTypeReady && !g_isWeaponBusy.load(std::memory_order_relaxed) && GetMagazineCount() > 0;
    }

    bool IsGunFiring()
    {
        return IsAimActive() && g_aimSubType.load(std::memory_order_relaxed) == kAimSubTypeShooting;
    }

    __int64 __fastcall MGSPW_AimUpdate_hook_dest(__int64 playerContext, __int64 aimState, int updateParameter)
    {
        if (updateParameter != kAimUpdateActiveTickParam || !playerContext || !aimState)
        {
            return g_aimUpdateHook.call<__int64>(playerContext, aimState, updateParameter);
        }

        const bool isRemoteOrOther = (*reinterpret_cast<const uint8_t *>(playerContext + kPlayerIsRemoteFlagOffset) & kPlayerIsRemoteFlagMask) != 0;
        if (isRemoteOrOther)
        {
            return g_aimUpdateHook.call<__int64>(playerContext, aimState, updateParameter);
        }

        g_lastAimTickMs.store(GetTickCount64(), std::memory_order_relaxed);

        const uint8_t subType = *reinterpret_cast<const uint8_t *>(aimState + kAimSubTypeOffset);
        const int32_t cooldownTimer = *reinterpret_cast<const int32_t *>(aimState + kAimCooldownOffset);
        const uint64_t *playerFlagsE0 = *reinterpret_cast<uint64_t *const *>(playerContext + kPlayerFlagsE0Offset);
        const bool isBusyFlagSet = playerFlagsE0 && (*playerFlagsE0 & kPlayerWeaponBusyBitMask) != 0;

        g_aimSubType.store(subType, std::memory_order_relaxed);
        g_isWeaponBusy.store(cooldownTimer > 0 || isBusyFlagSet, std::memory_order_relaxed);

        return g_aimUpdateHook.call<__int64>(playerContext, aimState, updateParameter);
    }

    enum class WeaponId : uint16_t
    {
        None = 0,
        // Melee & Pistols
        StunRod = 1,
        Mk22Start = 2,
        Mk22End = 6,
        EzGunStart = 7,
        EzGunEnd = 14,
        M1911A1Start = 15,
        M1911A1End = 19,
        PmPb6P9Start = 20,
        PmPb6P9End = 22,
        M19Start = 23,
        M19End = 25,
        KampfpistoleC96Start = 26,
        KampfpistoleC96End = 30,
        SupportMarkerStart = 31,
        SupportMarkerEnd = 36,
        Banana = 37,
        // Shotguns
        TwinBarrelStart = 38,
        TwinBarrelEnd = 45,
        M37Start = 46,
        M37End = 51,
        Spas12Start = 52,
        Spas12End = 54,
        Caw = 55,
        // Assault Rifles
        M16A1Start = 56,
        M16A1End = 60,
        Patriot = 61,
        M16A1M653Start = 62,
        M16A1M653End = 70,
        Rk47AdmStart = 71,
        Rk47AdmEnd = 76,
        RpkStart = 77,
        RpkEnd = 78,
        FalStart = 79,
        FalEnd = 81,
        SugG11Start = 82,
        SugG11End = 83,
        Musket = 84,
        // SMGs
        M10Start = 85,
        M10End = 87,
        Uz61Start = 88,
        Uz61End = 90,
        Mp5Start = 91,
        Mp5End = 93,
        M1928A1Start = 94,
        M1928A1End = 96,
        // Sniper Rifles & Special
        M1CM21Start = 97,
        M1CM21End = 103,
        M700MosinStart = 104,
        M700MosinEnd = 113,
        SvdWa2000Start = 114,
        SvdWa2000End = 120,
        PtrdPtrsStart = 121,
        PtrdPtrsEnd = 123,
        StealthGunStart = 124,
        StealthGunEnd = 126,
        RailgunStart = 127,
        RailgunEnd = 130,
        // Machine Guns & EMW
        M60Start = 131,
        M60End = 134,
        M63A1Start = 135,
        M63A1End = 137,
        PkgStart = 138,
        PkgEnd = 142,
        Mg3Start = 143,
        Mg3End = 146,
        M134 = 147,
        EmwGun = 148,
        // Launchers & Slingshot
        LawRpgStart = 149,
        LawRpgEnd = 159,
        FimStart = 160,
        FimEnd = 162,
        CarlGustavM47Start = 163,
        CarlGustavM47End = 173,
        SlingshotStart = 174,
        SlingshotEnd = 177,
        // Thrown
        ThrownGrenadeStart = 178,
        ThrownGrenadeEnd = 197,
        EmptyMag = 198,
        ThrownUtilityStart = 199,
        ThrownUtilityEnd = 211,
        // Placed
        PlacedExplosiveStart = 212,
        PlacedExplosiveEnd = 221,
        MagazineStart = 222,
        MagazineEnd = 230,
        MineDecoyStart = 231,
        MineDecoyEnd = 246,
        CookbookStart = 247,
        CookbookEnd = 251,
        SetMarkerStart = 252,
        SetMarkerEnd = 253,
    };

    enum class TriggerEffectType : uint8_t
    {
        Shot,
        Auto,
        Resist
    };

    struct TriggerProfile
    {
        WeaponId minWeaponId;
        WeaponId maxWeaponId;
        TriggerEffectType type;
        uint8_t paramA; // Shot: start | Auto: amplitude | Resist: position
        uint8_t paramB; // Shot: end   | Auto: frequency | Resist: strength
        uint8_t paramC; // Shot: strength
    };

    constexpr TriggerProfile kWeaponTriggerProfiles[] = {
        // Melee & Pistols
        {WeaponId::StunRod, WeaponId::StunRod, TriggerEffectType::Shot, 2, 4, 3},
        {WeaponId::Mk22Start, WeaponId::Mk22End, TriggerEffectType::Shot, 3, 5, 3},
        {WeaponId::EzGunStart, WeaponId::EzGunEnd, TriggerEffectType::Shot, 3, 5, 3},
        {WeaponId::M1911A1Start, WeaponId::M1911A1End, TriggerEffectType::Shot, 3, 5, 6},
        {WeaponId::PmPb6P9Start, WeaponId::PmPb6P9End, TriggerEffectType::Shot, 3, 5, 5},
        {WeaponId::M19Start, WeaponId::M19End, TriggerEffectType::Shot, 2, 7, 6},
        {WeaponId::KampfpistoleC96Start, WeaponId::KampfpistoleC96End, TriggerEffectType::Shot, 3, 5, 5},
        {WeaponId::SupportMarkerStart, WeaponId::SupportMarkerEnd, TriggerEffectType::Shot, 3, 5, 4},
        {WeaponId::Banana, WeaponId::Banana, TriggerEffectType::Resist, 2, 2, 0},

        // Shotguns
        {WeaponId::TwinBarrelStart, WeaponId::TwinBarrelEnd, TriggerEffectType::Shot, 2, 5, 8},
        {WeaponId::M37Start, WeaponId::M37End, TriggerEffectType::Shot, 2, 6, 8},
        {WeaponId::Spas12Start, WeaponId::Spas12End, TriggerEffectType::Shot, 2, 5, 7},
        {WeaponId::Caw, WeaponId::Caw, TriggerEffectType::Auto, 8, 4, 0},

        // Assault Rifles
        {WeaponId::M16A1Start, WeaponId::M16A1End, TriggerEffectType::Auto, 6, 13, 0},
        {WeaponId::Patriot, WeaponId::Patriot, TriggerEffectType::Auto, 6, 14, 0},
        {WeaponId::M16A1M653Start, WeaponId::M16A1M653End, TriggerEffectType::Auto, 6, 13, 0},
        {WeaponId::Rk47AdmStart, WeaponId::Rk47AdmEnd, TriggerEffectType::Auto, 7, 10, 0},
        {WeaponId::RpkStart, WeaponId::RpkEnd, TriggerEffectType::Auto, 7, 11, 0},
        {WeaponId::FalStart, WeaponId::FalEnd, TriggerEffectType::Auto, 8, 11, 0},
        {WeaponId::SugG11Start, WeaponId::SugG11End, TriggerEffectType::Auto, 5, 15, 0},
        {WeaponId::Musket, WeaponId::Musket, TriggerEffectType::Shot, 4, 8, 8},

        // SMGs
        {WeaponId::M10Start, WeaponId::M10End, TriggerEffectType::Auto, 5, 18, 0},
        {WeaponId::Uz61Start, WeaponId::Uz61End, TriggerEffectType::Auto, 4, 14, 0},
        {WeaponId::Mp5Start, WeaponId::Mp5End, TriggerEffectType::Auto, 4, 13, 0},
        {WeaponId::M1928A1Start, WeaponId::M1928A1End, TriggerEffectType::Auto, 5, 12, 0},

        // Sniper Rifles & Special
        {WeaponId::M1CM21Start, WeaponId::M1CM21End, TriggerEffectType::Shot, 3, 5, 6},
        {WeaponId::M700MosinStart, WeaponId::M700MosinEnd, TriggerEffectType::Shot, 4, 6, 7},
        {WeaponId::SvdWa2000Start, WeaponId::SvdWa2000End, TriggerEffectType::Shot, 3, 6, 7},
        {WeaponId::PtrdPtrsStart, WeaponId::PtrdPtrsEnd, TriggerEffectType::Shot, 3, 7, 8},
        {WeaponId::StealthGunStart, WeaponId::StealthGunEnd, TriggerEffectType::Shot, 3, 4, 2},
        {WeaponId::RailgunStart, WeaponId::RailgunEnd, TriggerEffectType::Resist, 3, 7, 0},

        // Machine Guns & EMW
        {WeaponId::M60Start, WeaponId::M60End, TriggerEffectType::Auto, 8, 9, 0},
        {WeaponId::M63A1Start, WeaponId::M63A1End, TriggerEffectType::Auto, 7, 12, 0},
        {WeaponId::PkgStart, WeaponId::PkgEnd, TriggerEffectType::Auto, 8, 11, 0},
        {WeaponId::Mg3Start, WeaponId::Mg3End, TriggerEffectType::Auto, 8, 20, 0},
        {WeaponId::M134, WeaponId::M134, TriggerEffectType::Auto, 8, 40, 0},
        {WeaponId::EmwGun, WeaponId::EmwGun, TriggerEffectType::Auto, 4, 60, 0},

        // Launchers & Slingshot
        {WeaponId::LawRpgStart, WeaponId::LawRpgEnd, TriggerEffectType::Shot, 5, 8, 8},
        {WeaponId::FimStart, WeaponId::FimEnd, TriggerEffectType::Shot, 4, 7, 7},
        {WeaponId::CarlGustavM47Start, WeaponId::CarlGustavM47End, TriggerEffectType::Shot, 5, 8, 8},
        {WeaponId::SlingshotStart, WeaponId::SlingshotEnd, TriggerEffectType::Resist, 2, 5, 0},

        // Thrown
        {WeaponId::ThrownGrenadeStart, WeaponId::ThrownGrenadeEnd, TriggerEffectType::Resist, 4, 3, 0},
        {WeaponId::EmptyMag, WeaponId::EmptyMag, TriggerEffectType::Resist, 4, 1, 0},
        {WeaponId::ThrownUtilityStart, WeaponId::ThrownUtilityEnd, TriggerEffectType::Resist, 4, 3, 0},

        // Placed
        {WeaponId::PlacedExplosiveStart, WeaponId::PlacedExplosiveEnd, TriggerEffectType::Shot, 2, 4, 3},
        {WeaponId::MagazineStart, WeaponId::MagazineEnd, TriggerEffectType::Resist, 4, 1, 0},
        {WeaponId::MineDecoyStart, WeaponId::MineDecoyEnd, TriggerEffectType::Shot, 2, 4, 3},
        {WeaponId::CookbookStart, WeaponId::CookbookEnd, TriggerEffectType::Resist, 4, 1, 0},
        {WeaponId::SetMarkerStart, WeaponId::SetMarkerEnd, TriggerEffectType::Shot, 2, 4, 3},
    };

    ScePadTriggerEffectParam CreateTriggerEffectForWeapon(uint16_t weaponId)
    {
        ScePadTriggerEffectParam effectParam{};
        effectParam.triggerMask = SCE_PAD_TRIGGER_EFFECT_TRIGGER_MASK_R2;
        if (weaponId == 0)
        {
            return effectParam;
        }

        const WeaponId typedWeaponId = static_cast<WeaponId>(weaponId);
        TriggerProfile effectProfile{
            typedWeaponId,
            typedWeaponId,
            TriggerEffectType::Shot,
            kDefaultTriggerStartPosition,
            kDefaultTriggerEndPosition,
            kDefaultTriggerStrength,
        };

        bool isKnownWeapon = false;
        for (const auto &entry : kWeaponTriggerProfiles)
        {
            if (typedWeaponId >= entry.minWeaponId && typedWeaponId <= entry.maxWeaponId)
            {
                effectProfile = entry;
                isKnownWeapon = true;
                break;
            }
        }

        if (!isKnownWeapon)
        {
            spdlog::info("MGSPW: Steam Input Gimmicks: Unknown weapon ID: {}", weaponId);
        }

        auto &rightTrigger = effectParam.command[SCE_PAD_TRIGGER_EFFECT_PARAM_INDEX_FOR_R2];
        switch (effectProfile.type)
        {
        case TriggerEffectType::Shot:
            rightTrigger.mode = SCE_PAD_TRIGGER_EFFECT_MODE_WEAPON;
            rightTrigger.commandData.weaponParam = {effectProfile.paramA, effectProfile.paramB, effectProfile.paramC};
            break;
        case TriggerEffectType::Auto:
            rightTrigger.mode = SCE_PAD_TRIGGER_EFFECT_MODE_VIBRATION;
            rightTrigger.commandData.vibrationParam = {kAutoTriggerStartPosition, effectProfile.paramA, effectProfile.paramB};
            break;
        case TriggerEffectType::Resist:
            rightTrigger.mode = SCE_PAD_TRIGGER_EFFECT_MODE_FEEDBACK;
            rightTrigger.commandData.feedbackParam = {effectProfile.paramA, effectProfile.paramB};
            break;
        }

        return effectParam;
    }

    DWORD WINAPI SteamInputTriggerThread(LPVOID)
    {
        HMODULE steamApiModule = nullptr;
        while (!(steamApiModule = GetModuleHandleW(L"steam_api64.dll")))
        {
            Sleep(kSteamPollIntervalMs);
        }

        const auto getInput = reinterpret_cast<GetInputFunction>(GetProcAddress(steamApiModule, "SteamAPI_SteamInput_v006"));
        const auto initSteamInput = reinterpret_cast<InitFunction>(GetProcAddress(steamApiModule, "SteamAPI_ISteamInput_Init"));
        const auto runFrame = reinterpret_cast<RunFrameFunction>(GetProcAddress(steamApiModule, "SteamAPI_ISteamInput_RunFrame"));
        const auto getConnectedControllers = reinterpret_cast<GetConnectedControllersFunction>(GetProcAddress(steamApiModule, "SteamAPI_ISteamInput_GetConnectedControllers"));
        const auto setTriggerEffect = reinterpret_cast<SetDualSenseTriggerEffectFunction>(GetProcAddress(steamApiModule, "SteamAPI_ISteamInput_SetDualSenseTriggerEffect"));

        if (!getInput || !initSteamInput || !runFrame || !getConnectedControllers || !setTriggerEffect)
        {
            spdlog::error("MGSPW: Steam Input Gimmicks: steam_api64.dll is missing required Steam Input exports.");
            return 0;
        }

        void *steamInput = nullptr;
        while (!(steamInput = getInput()) || !initSteamInput(steamInput, false))
        {
            Sleep(kSteamPollIntervalMs);
        }

        spdlog::info("MGSPW: Steam Input Gimmicks: Steam Input initialized.");

        uint16_t previousWeaponId = kInvalidWeaponId;
        int previousControllerCount = -1;

        for (;;)
        {
            runFrame(steamInput, false);

            uint64_t controllerHandles[kMaxSteamControllers]{};
            const int controllerCount = getConnectedControllers(steamInput, controllerHandles);
            const uint16_t effectiveWeaponId = (IsCharacterControllable() && (IsGunFirable() || IsGunFiring())) ? GetCurrentWeaponId() : 0;

            if (effectiveWeaponId != previousWeaponId || controllerCount != previousControllerCount)
            {
                previousWeaponId = effectiveWeaponId;
                previousControllerCount = controllerCount;

                const ScePadTriggerEffectParam effectParam = CreateTriggerEffectForWeapon(effectiveWeaponId);
                for (int i = 0; i < controllerCount; ++i)
                {
                    setTriggerEffect(steamInput, controllerHandles[i], &effectParam);
                }
            }

            Sleep(kTriggerPollIntervalMs);
        }
    }
}

void MGSPW_SteamInputGimmicks::Apply()
{
    if (!bEnabled || !(eGameType & MGSPW) || g_hudPointer)
    {
        return;
    }

    uint8_t *hudWeaponScan = Memory::PatternScanUnique(baseModule,
                                                       "48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18 57 41 54 41 55 41 56 41 57 "
                                                       "48 83 EC 40 8B 05 ?? ?? ?? ?? 48 8B 3D ?? ?? ?? ?? 44 0F B6 F1",
                                                       "MGSPW: Steam Input Gimmicks | HUD weapon");
    uint8_t *gameStateScan = Memory::PatternScanUnique(baseModule,
                                                       "8B 0D ?? ?? ?? ?? 0F BA F1 0A 89 1D ?? ?? ?? ?? 8B C1 89 0D ?? ?? ?? ?? 0B 05 ?? ?? ?? ??",
                                                       "MGSPW: Steam Input Gimmicks | Game State");
    uint8_t *aimUpdateScan = Memory::PatternScanUnique(baseModule,
                                                       "40 53 56 57 48 81 EC D0 00 00 00 0F 29 B4 24 B0 00 00 00 "
                                                       "48 8B 05 ?? ?? ?? ?? 48 33 C4 48 89 84 24 90 00 00 00 "
                                                       "48 8B 81 E0 00 00 00 48 8B F9 48 B9 00 00 00 00 00 00 00 08",
                                                       "MGSPW: Steam Input Gimmicks | Aim Update");

    if (!hudWeaponScan || !gameStateScan || !aimUpdateScan)
    {
        return;
    }

    g_hudPointer = reinterpret_cast<uint8_t **>(Memory::GetRipRelativeAddress(hudWeaponScan + kHudRipRelativeOffset, kHudRipDispOffset, kHudRipInstructionLength));
    g_gameStatePointer = reinterpret_cast<uint32_t *>(Memory::GetRipRelativeAddress(gameStateScan, kGameStateRipDispOffset, kGameStateRipInstructionLength));

    g_aimUpdateHook = safetyhook::create_inline(aimUpdateScan, MGSPW_AimUpdate_hook_dest);
    LOG_HOOK(g_aimUpdateHook, "MGSPW: Steam Input Gimmicks | Aim Update")
    if (!g_aimUpdateHook)
    {
        return;
    }

    HANDLE workerThread = CreateThread(nullptr, 0, SteamInputTriggerThread, nullptr, 0, nullptr);
    if (!workerThread)
    {
        spdlog::error("MGSPW: Steam Input Gimmicks: Failed to create trigger polling thread.");
        return;
    }

    CloseHandle(workerThread);
}