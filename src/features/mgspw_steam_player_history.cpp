#include "stdafx.h"
#include "common.hpp"
#include "helper.hpp"
#include "logging.hpp"
#include "mgspw_steam_player_history.hpp"
#include <safetyhook.hpp>
#include <mutex>
#include <unordered_set>

namespace
{
    constexpr DWORD kSteamPollIntervalMs = 500;
    constexpr size_t kSendMessageToUserVtableIndex = 0;
    constexpr size_t kAcceptSessionWithUserVtableIndex = 2;

    constexpr int32_t kIdentityTypeSteamId = 16;
    constexpr size_t kIdentityTypeOffset = 0x00;
    constexpr size_t kIdentitySteamIdOffset = 0x08;

    using GetInterfaceFunction = void *(*)();
    using SetPlayedWithFunction = void (*)(void *, uint64_t);

    void *g_steamFriends = nullptr;
    SetPlayedWithFunction g_setPlayedWith = nullptr;
    SafetyHookInline g_sendMessageToUserHook{};
    SafetyHookInline g_acceptSessionWithUserHook{};

    std::mutex g_seenPlayersMutex{};
    std::unordered_set<uint64_t> g_seenPlayerSteamIds{};
    bool g_isInitialized = false;

    uint64_t ExtractSteamIdFromIdentity(const void *identityRemote)
    {
        if (!identityRemote)
        {
            return 0;
        }

        const auto *bytes = reinterpret_cast<const uint8_t *>(identityRemote);
        const int32_t identityType = *reinterpret_cast<const int32_t *>(bytes + kIdentityTypeOffset);
        if (identityType != kIdentityTypeSteamId)
        {
            return 0;
        }

        return *reinterpret_cast<const uint64_t *>(bytes + kIdentitySteamIdOffset);
    }

    void RecordPlayedWith(uint64_t steamId)
    {
        if (steamId == 0 || !g_steamFriends || !g_setPlayedWith)
        {
            return;
        }

        {
            std::lock_guard<std::mutex> lock(g_seenPlayersMutex);
            if (!g_seenPlayerSteamIds.insert(steamId).second)
            {
                return;
            }
        }

        g_setPlayedWith(g_steamFriends, steamId);
        spdlog::info("MGSPW: Steam Player History: Recorded SteamID {} via SetPlayedWith.", steamId);
    }

    int __fastcall SendMessageToUser_hook_dest(void *networkingMessages, const void *identityRemote, const void *data, uint32_t dataSize, int sendFlags, int remoteChannel)
    {
        const uint64_t remoteSteamId = ExtractSteamIdFromIdentity(identityRemote);
        if (remoteSteamId != 0)
        {
            RecordPlayedWith(remoteSteamId);
        }

        return g_sendMessageToUserHook.call<int>(networkingMessages, identityRemote, data, dataSize, sendFlags, remoteChannel);
    }

    bool __fastcall AcceptSessionWithUser_hook_dest(void *networkingMessages, const void *identityRemote)
    {
        const uint64_t remoteSteamId = ExtractSteamIdFromIdentity(identityRemote);
        spdlog::info("MGSPW: Steam Player History: AcceptSessionWithUser called (steamId={}).", remoteSteamId);

        RecordPlayedWith(remoteSteamId);
        return g_acceptSessionWithUserHook.call<bool>(networkingMessages, identityRemote);
    }

    DWORD WINAPI SteamPlayerHistoryThread(LPVOID)
    {
        HMODULE steamApiModule = nullptr;
        while (!(steamApiModule = GetModuleHandleW(L"steam_api64.dll")))
        {
            Sleep(kSteamPollIntervalMs);
        }

        const auto getFriends = reinterpret_cast<GetInterfaceFunction>(GetProcAddress(steamApiModule, "SteamAPI_SteamFriends_v017"));
        const auto getNetworkingMessages = reinterpret_cast<GetInterfaceFunction>(GetProcAddress(steamApiModule, "SteamAPI_SteamNetworkingMessages_SteamAPI_v002"));
        const auto setPlayedWith = reinterpret_cast<SetPlayedWithFunction>(GetProcAddress(steamApiModule, "SteamAPI_ISteamFriends_SetPlayedWith"));

        if (!getFriends || !getNetworkingMessages || !setPlayedWith)
        {
            spdlog::error("MGSPW: Steam Player History: steam_api64.dll is missing required Steamworks exports.");
            return 0;
        }

        void *networkingMessages = nullptr;
        while (!(g_steamFriends = getFriends()) || !(networkingMessages = getNetworkingMessages()))
        {
            Sleep(kSteamPollIntervalMs);
        }

        void **networkingMessagesVtable = *reinterpret_cast<void ***>(networkingMessages);
        void *sendMessageToUserAddress = networkingMessagesVtable[kSendMessageToUserVtableIndex];
        void *acceptSessionWithUserAddress = networkingMessagesVtable[kAcceptSessionWithUserVtableIndex];

        g_setPlayedWith = setPlayedWith;

        g_sendMessageToUserHook = safetyhook::create_inline(sendMessageToUserAddress, SendMessageToUser_hook_dest);
        LOG_HOOK(g_sendMessageToUserHook, "MGSPW: Steam Player History | ISteamNetworkingMessages::SendMessageToUser")

        g_acceptSessionWithUserHook = safetyhook::create_inline(acceptSessionWithUserAddress, AcceptSessionWithUser_hook_dest);
        LOG_HOOK(g_acceptSessionWithUserHook, "MGSPW: Steam Player History | ISteamNetworkingMessages::AcceptSessionWithUser")

        if (!g_sendMessageToUserHook && !g_acceptSessionWithUserHook)
        {
            return 0;
        }

        spdlog::info("MGSPW: Steam Player History: Active (SendMessageToUser vtable[{}] @ 0x{:X}, AcceptSessionWithUser vtable[{}] @ 0x{:X}).",
                     kSendMessageToUserVtableIndex,
                     reinterpret_cast<uintptr_t>(sendMessageToUserAddress),
                     kAcceptSessionWithUserVtableIndex,
                     reinterpret_cast<uintptr_t>(acceptSessionWithUserAddress));
        return 0;
    }
}

void MGSPW_SteamPlayerHistory::Apply()
{
    if (!(eGameType & MGSPW) || g_isInitialized)
    {
        return;
    }

    g_isInitialized = true;

    HANDLE workerThread = CreateThread(nullptr, 0, SteamPlayerHistoryThread, nullptr, 0, nullptr);
    if (!workerThread)
    {
        spdlog::error("MGSPW: Steam Player History: Failed to create initialization thread.");
        return;
    }

    CloseHandle(workerThread);
}