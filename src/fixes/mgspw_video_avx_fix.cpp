#include "stdafx.h"

#include "common.hpp"
#include "mgspw_video_avx_fix.hpp"

void MGSPW_VideoAvxFix::Apply()
{
    if (IsProcessorFeaturePresent(PF_AVX_INSTRUCTIONS_AVAILABLE))
    {
        return;
    }

    constexpr auto pszFix = "MGSPW: Video AVX Crash Fix";
    //sub_14005F8C0+4
    auto* pCopy = Memory::PatternScanUnique(baseModule, "45 33 D2 49 83 F8", pszFix);
    //sub_140060A00+328
    auto* pFirstRow = Memory::PatternScanUnique(baseModule, "76 ?? 49 8B C8 48 8B D3 49 2B D0 41 BA ?? ?? ?? ?? 4D 2B D0 0F 1F 40 ?? 0F 18 89 ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? 49 83 C1 ?? 48 8D 49 ?? ?? ?? ?? ?? 49 3B C3 72 ?? C5 F8 77 4D 3B CB 73 ?? ?? ?? ?? ?? 4C 2B C3 49 8B D3 49 2B D1 66 66 0F 1F 84 00 ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? 48 8D 49 ?? 48 83 EA ?? 75 ?? 0F AE F8 FF C6 45 03 F5 44 8B 87", pszFix);
    //sub_140060A00+418
    auto* pSecondRow = Memory::PatternScanUnique(baseModule, "76 ?? 49 8B C8 48 8B D3 49 2B D0 41 BA ?? ?? ?? ?? 4D 2B D0 0F 1F 40 ?? 0F 18 89 ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? 49 83 C1 ?? 48 8D 49 ?? ?? ?? ?? ?? 49 3B C3 72 ?? C5 F8 77 4D 3B CB 73 ?? ?? ?? ?? ?? 4C 2B C3 49 8B D3 49 2B D1 66 66 0F 1F 84 00 ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? 48 8D 49 ?? 48 83 EA ?? 75 ?? 0F AE F8 FF C6 45 03 F5 8B 87", pszFix);

    if (!pCopy || !pFirstRow || !pSecondRow)
    {
        spdlog::error("{}: Missing pattern. Failed to apply fix.", pszFix);
    }
    else
    {
        auto* pBranch = pCopy + 7;
        if (pCopy[6] != 0x1F || pBranch[0] != 0x76 || pBranch[1] != 0x40 || pFirstRow[1] != 0x3A || pSecondRow[1] != 0x3A)
        {
            spdlog::error("{}: Unexpected bytes. Failed to apply fix.", pszFix);
            return;
        }

        for (auto* pSite : { pBranch, pFirstRow, pSecondRow })
        {
            Memory::Write<uint8_t>(reinterpret_cast<uintptr_t>(pSite), 0xEB);
            FlushInstructionCache(GetCurrentProcess(), pSite, 1);
        }
        spdlog::info("{}: AVX unavailable. Fix applied.", pszFix);
    }
}
