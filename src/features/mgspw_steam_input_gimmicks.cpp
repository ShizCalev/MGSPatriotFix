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

        __try
        {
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
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            g_aimSubType.store(0, std::memory_order_relaxed);
            g_isWeaponBusy.store(true, std::memory_order_relaxed);
        }

        return g_aimUpdateHook.call<__int64>(playerContext, aimState, updateParameter);
    }
    
    enum class WeaponId : uint16_t
    {
        None = 0,
        StunRod = 1,
        // Pistols
        Mk22 = 5,
        EzGunLR = 7,
        EzGunPR = 11,
        M1911A1 = 15,
        M1911CT = 17,
        PM = 20,
        PB6P9 = 21,
        M19 = 23,
        KPistol = 26,
        C96 = 28,
        SupplyMk = 31,
        StrikeMk = 34,
        Banana = 37,
        // Shotguns
        TwinBarrel = 41,
        TwinBarrelR = 46,
        M37 = 49,
        M37LB = 53,
        M37ACM = 54,
        Spas12 = 55,
        Caw = 58,
        // SMGs
        M1928A1 = 61,
        M10 = 64,
        M10SP = 65,
        M10BJ = 66,
        Mp5A2 = 67,
        Mp5SD2 = 69,
        Uz61 = 70,
        Vz61 = 75,
        // Rifles
        M16A1 = 76,
        M16A1Stg = 79,
        M16A1GL = 83,
        M16A1Sgl = 87,
        Patriot = 91,
        M653 = 92,
        M653GL = 94,
        M653Stg = 96,
        M653Sgl = 98,
        RK47 = 100,
        RK47GL = 101,
        RK47Sgl = 103,
        Adm63 = 105,
        Adm65 = 106,
        Rpk = 108,
        Fal = 110,
        Sug = 113,
        G11 = 114,
        Musket = 115,
        // Machine guns, EMW
        M60 = 137,
        M60AP = 138,
        M60SB = 139,
        M63A1 = 141,
        Pkm = 144,
        Mg3 = 149,
        Mg3AP = 150,
        M134 = 153,
        EmwGun = 154,
        // Snipers, railguns
        M1C = 159,
        M1CPR = 161,
        M21 = 163,
        M700 = 166,
        M700BB = 167,
        M700LR = 169,
        MNagant = 171,
        Svd = 176,
        SvdHC = 178,
        SvdNV = 179,
        WA2000 = 180,
        Ptrd1941 = 183,
        Ptrs1941 = 185,
        Railgun = 186,
        RgDynamo = 189,
        // Launchers, special
        Law = 204,
        M202A1 = 208,
        Rpg2 = 211,
        Rpg7 = 212,
        Fim43 = 215,
        Xfim92A = 216,
        CarlGustav = 218,
        CarlGustavMP = 222,
        CarlGustavFR = 225,
        M47 = 228,
        StealthGun = 229,
        SlingPost = 232,
        SlingBand = 233,
        // Thrown
        Grenade = 248,
        StunGrenade = 253,
        ChaffGrenade = 258,
        SmokeGrenade = 263,
        SmokeRed = 268,
        SmokeBlue = 269,
        SmokeGreen = 270,
        SmokeYellow = 271,
        SmokeBlack = 272,
        SleepGrenade = 273,
        EmptyMag = 278,
        EmNet = 281,
        Magazine = 292,
        // Placed
        C4 = 282,
        Claymore = 287,
        AtMine = 312,
        Decoy = 317,
        AerialMine = 322,
        FultonMine = 328,
        // Books, CT guns
        Cookbook = 302,
        SolidMag = 307,
        LiquidMag = 308,
        SolidusMag = 309,
        SuperMag = 310,
        HobbyMag = 311,
        CtGunSM = 588,
        CtGunST = 589,
    };

    enum class TriggerEffectType : uint8_t
    {
        Shot,
        Auto,
        Resist
    };

    struct TriggerProfile
    {
        WeaponId id;
        TriggerEffectType type;
        uint8_t paramA; // Shot: start | Auto: amplitude | Resist: position
        uint8_t paramB; // Shot: end   | Auto: frequency | Resist: strength
        uint8_t paramC; // Shot: strength
    };

    constexpr TriggerProfile kWeaponTriggerProfiles[] = {
        {WeaponId::StunRod, TriggerEffectType::Shot, 2, 4, 3},
        {WeaponId::Mk22, TriggerEffectType::Shot, 3, 5, 3},
        {WeaponId::EzGunLR, TriggerEffectType::Shot, 3, 5, 3},
        {WeaponId::EzGunPR, TriggerEffectType::Shot, 3, 5, 3},
        {WeaponId::M1911A1, TriggerEffectType::Shot, 3, 5, 6},
        {WeaponId::M1911CT, TriggerEffectType::Shot, 3, 5, 6},
        {WeaponId::PM, TriggerEffectType::Shot, 3, 5, 5},
        {WeaponId::PB6P9, TriggerEffectType::Shot, 3, 5, 5},
        {WeaponId::M19, TriggerEffectType::Shot, 2, 7, 6},
        {WeaponId::KPistol, TriggerEffectType::Shot, 3, 5, 5},
        {WeaponId::C96, TriggerEffectType::Shot, 3, 5, 5},
        {WeaponId::SupplyMk, TriggerEffectType::Shot, 3, 5, 4},
        {WeaponId::StrikeMk, TriggerEffectType::Shot, 3, 5, 4},
        {WeaponId::Banana, TriggerEffectType::Resist, 2, 2, 0},

        {WeaponId::TwinBarrel, TriggerEffectType::Shot, 2, 5, 8},
        {WeaponId::TwinBarrelR, TriggerEffectType::Shot, 2, 5, 8},
        {WeaponId::M37, TriggerEffectType::Shot, 2, 6, 8},
        {WeaponId::M37LB, TriggerEffectType::Shot, 2, 6, 8},
        {WeaponId::M37ACM, TriggerEffectType::Shot, 2, 6, 8},
        {WeaponId::Spas12, TriggerEffectType::Shot, 2, 5, 7},
        {WeaponId::Caw, TriggerEffectType::Auto, 8, 4, 0},

        {WeaponId::M1928A1, TriggerEffectType::Auto, 5, 12, 0},
        {WeaponId::M10, TriggerEffectType::Auto, 5, 18, 0},
        {WeaponId::M10SP, TriggerEffectType::Auto, 5, 18, 0},
        {WeaponId::M10BJ, TriggerEffectType::Auto, 5, 18, 0},
        {WeaponId::Mp5A2, TriggerEffectType::Auto, 4, 13, 0},
        {WeaponId::Mp5SD2, TriggerEffectType::Auto, 4, 13, 0},
        {WeaponId::Uz61, TriggerEffectType::Auto, 4, 14, 0},
        {WeaponId::Vz61, TriggerEffectType::Auto, 4, 14, 0},

        {WeaponId::M16A1, TriggerEffectType::Auto, 6, 13, 0},
        {WeaponId::M16A1Stg, TriggerEffectType::Auto, 6, 13, 0},
        {WeaponId::M16A1GL, TriggerEffectType::Auto, 6, 13, 0},
        {WeaponId::M16A1Sgl, TriggerEffectType::Auto, 6, 13, 0},
        {WeaponId::Patriot, TriggerEffectType::Auto, 6, 14, 0},
        {WeaponId::M653, TriggerEffectType::Auto, 6, 13, 0},
        {WeaponId::M653GL, TriggerEffectType::Auto, 6, 13, 0},
        {WeaponId::M653Stg, TriggerEffectType::Auto, 6, 13, 0},
        {WeaponId::M653Sgl, TriggerEffectType::Auto, 6, 13, 0},
        {WeaponId::RK47, TriggerEffectType::Auto, 7, 10, 0},
        {WeaponId::RK47GL, TriggerEffectType::Auto, 7, 10, 0},
        {WeaponId::RK47Sgl, TriggerEffectType::Auto, 7, 10, 0},
        {WeaponId::Adm63, TriggerEffectType::Auto, 7, 10, 0},
        {WeaponId::Adm65, TriggerEffectType::Auto, 7, 10, 0},
        {WeaponId::Rpk, TriggerEffectType::Auto, 7, 11, 0},
        {WeaponId::Fal, TriggerEffectType::Auto, 8, 11, 0},
        {WeaponId::Sug, TriggerEffectType::Auto, 5, 15, 0},
        {WeaponId::G11, TriggerEffectType::Auto, 5, 15, 0},
        {WeaponId::Musket, TriggerEffectType::Shot, 4, 8, 8},

        {WeaponId::M60, TriggerEffectType::Auto, 8, 9, 0},
        {WeaponId::M60AP, TriggerEffectType::Auto, 8, 9, 0},
        {WeaponId::M60SB, TriggerEffectType::Auto, 8, 9, 0},
        {WeaponId::M63A1, TriggerEffectType::Auto, 7, 12, 0},
        {WeaponId::Pkm, TriggerEffectType::Auto, 8, 11, 0},
        {WeaponId::Mg3, TriggerEffectType::Auto, 8, 20, 0},
        {WeaponId::Mg3AP, TriggerEffectType::Auto, 8, 20, 0},
        {WeaponId::M134, TriggerEffectType::Auto, 8, 40, 0},
        {WeaponId::EmwGun, TriggerEffectType::Auto, 4, 60, 0},

        {WeaponId::M1C, TriggerEffectType::Shot, 3, 5, 6},
        {WeaponId::M1CPR, TriggerEffectType::Shot, 3, 5, 6},
        {WeaponId::M21, TriggerEffectType::Shot, 3, 5, 6},
        {WeaponId::M700, TriggerEffectType::Shot, 4, 6, 7},
        {WeaponId::M700BB, TriggerEffectType::Shot, 4, 6, 7},
        {WeaponId::M700LR, TriggerEffectType::Shot, 4, 6, 7},
        {WeaponId::MNagant, TriggerEffectType::Shot, 4, 6, 7},
        {WeaponId::Svd, TriggerEffectType::Shot, 3, 6, 7},
        {WeaponId::SvdHC, TriggerEffectType::Shot, 3, 6, 7},
        {WeaponId::SvdNV, TriggerEffectType::Shot, 3, 6, 7},
        {WeaponId::WA2000, TriggerEffectType::Shot, 3, 6, 7},
        {WeaponId::Ptrd1941, TriggerEffectType::Shot, 3, 7, 8},
        {WeaponId::Ptrs1941, TriggerEffectType::Shot, 3, 7, 8},
        {WeaponId::Railgun, TriggerEffectType::Resist, 3, 7, 0},
        {WeaponId::RgDynamo, TriggerEffectType::Resist, 3, 7, 0},

        {WeaponId::Law, TriggerEffectType::Shot, 5, 8, 8},
        {WeaponId::M202A1, TriggerEffectType::Shot, 5, 8, 8},
        {WeaponId::Rpg2, TriggerEffectType::Shot, 5, 8, 8},
        {WeaponId::Rpg7, TriggerEffectType::Shot, 5, 8, 8},
        {WeaponId::Fim43, TriggerEffectType::Shot, 4, 7, 7},
        {WeaponId::Xfim92A, TriggerEffectType::Shot, 4, 7, 7},
        {WeaponId::CarlGustav, TriggerEffectType::Shot, 5, 8, 8},
        {WeaponId::CarlGustavMP, TriggerEffectType::Shot, 5, 8, 8},
        {WeaponId::CarlGustavFR, TriggerEffectType::Shot, 5, 8, 8},
        {WeaponId::M47, TriggerEffectType::Shot, 5, 8, 8},
        {WeaponId::StealthGun, TriggerEffectType::Shot, 3, 4, 2},
        {WeaponId::SlingPost, TriggerEffectType::Resist, 2, 5, 0},
        {WeaponId::SlingBand, TriggerEffectType::Resist, 2, 5, 0},

        {WeaponId::Grenade, TriggerEffectType::Resist, 4, 3, 0},
        {WeaponId::StunGrenade, TriggerEffectType::Resist, 4, 3, 0},
        {WeaponId::ChaffGrenade, TriggerEffectType::Resist, 4, 3, 0},
        {WeaponId::SmokeGrenade, TriggerEffectType::Resist, 4, 3, 0},
        {WeaponId::SmokeRed, TriggerEffectType::Resist, 4, 3, 0},
        {WeaponId::SmokeBlue, TriggerEffectType::Resist, 4, 3, 0},
        {WeaponId::SmokeGreen, TriggerEffectType::Resist, 4, 3, 0},
        {WeaponId::SmokeYellow, TriggerEffectType::Resist, 4, 3, 0},
        {WeaponId::SmokeBlack, TriggerEffectType::Resist, 4, 3, 0},
        {WeaponId::SleepGrenade, TriggerEffectType::Resist, 4, 3, 0},
        {WeaponId::EmptyMag, TriggerEffectType::Resist, 4, 1, 0},
        {WeaponId::EmNet, TriggerEffectType::Resist, 4, 3, 0},
        {WeaponId::Magazine, TriggerEffectType::Resist, 4, 1, 0},

        {WeaponId::C4, TriggerEffectType::Shot, 2, 4, 3},
        {WeaponId::Claymore, TriggerEffectType::Shot, 2, 4, 3},
        {WeaponId::AtMine, TriggerEffectType::Shot, 2, 4, 3},
        {WeaponId::Decoy, TriggerEffectType::Shot, 2, 4, 3},
        {WeaponId::AerialMine, TriggerEffectType::Shot, 2, 4, 3},
        {WeaponId::FultonMine, TriggerEffectType::Shot, 2, 4, 3},
        {WeaponId::Cookbook, TriggerEffectType::Resist, 4, 1, 0},
        {WeaponId::SolidMag, TriggerEffectType::Resist, 4, 1, 0},
        {WeaponId::LiquidMag, TriggerEffectType::Resist, 4, 1, 0},
        {WeaponId::SolidusMag, TriggerEffectType::Resist, 4, 1, 0},
        {WeaponId::SuperMag, TriggerEffectType::Resist, 4, 1, 0},
        {WeaponId::HobbyMag, TriggerEffectType::Resist, 4, 1, 0},
        {WeaponId::CtGunSM, TriggerEffectType::Shot, 3, 5, 4},
        {WeaponId::CtGunST, TriggerEffectType::Shot, 3, 5, 4},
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
            TriggerEffectType::Shot,
            kDefaultTriggerStartPosition,
            kDefaultTriggerEndPosition,
            kDefaultTriggerStrength,
        };

        bool isKnownWeapon = false;
        for (const auto &entry : kWeaponTriggerProfiles)
        {
            if (entry.id == typedWeaponId)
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

        GetInputFunction getInput = nullptr;
        for (const char *interfaceName : {"SteamAPI_SteamInput_v006", "SteamAPI_SteamInput_v005"})
        {
            getInput = reinterpret_cast<GetInputFunction>(GetProcAddress(steamApiModule, interfaceName));
            if (getInput)
            {
                break;
            }
        }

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