#include <algorithm>
#include <mutex>
#include <vector>

#include <RED4ext/RED4ext.hpp>
#include <RED4ext/Memory/SharedPtr.hpp>
#include <RED4ext/ResourceLoader.hpp>
#include <RED4ext/SharedSpinLock.hpp>

#include "Hooks.hpp"
#include "LuminosityPatch.hpp"
#include "LunarPhases.hpp"

namespace LunarPhases
{

// ─── Hook state ──────────────────────────────────────────────────────────────

using IssueLoadingRequest_t =
    uintptr_t (*)(RED4ext::ResourceLoader*,
                  RED4ext::SharedPtr<RED4ext::ResourceToken<>>&,
                  const RED4ext::ResourceRequest&);

static IssueLoadingRequest_t                        s_originalLoadByRequest = nullptr;
static void*                                        s_hookTargetByRequest   = nullptr;
static const RED4ext::v1::Sdk*                      s_sdk                   = nullptr;
static RED4ext::v1::PluginHandle                    s_handle;

// Moon tokens from the loader cache (normally one); SwapMoonTexture() rewrites them all.
static std::vector<RED4ext::SharedPtr<RED4ext::ResourceToken<>>> g_moonTokens;
static std::mutex                                                g_moonTokensMutex;

// Original moon.xbm resources, held so swapping them out of a token can't free them
// (same use-after-free as g_phaseResources guards against).
static std::vector<RED4ext::Handle<RED4ext::CResource>> g_originalMoonResources;

// Gated to Running state: registering OnLoaded callbacks during the pre-Running
// startup burst (~12 k loads) would flood the job queue and trigger a deadlock assertion.
static std::atomic<bool>    s_runningActive{false};
static std::atomic<int32_t> s_preRunningLoadCount{0}; // resets each Running enter

// Canonical CResource handle for each phase, held so swaps never free one.
static RED4ext::Handle<RED4ext::CResource> g_phaseResources[kPhaseCount];

// Track the moon token the loader has cached; drop tokens the game has released.
// Caller must hold g_moonTokensMutex.
//
// Since 2.51 the moon load no longer reaches the hook (inlined call site), so we look the
// token up instead.  The cache entry is weak: while we hold the token the game gets it
// back, already swapped, on reload.  So only reap (use count <= 1) tokens that are no
// longer cached; the local `token` below keeps the cached one above 1.
static void SyncMoonTokensLocked()
{
    RED4ext::SharedPtr<RED4ext::ResourceToken<>> token;

    // Not after Shutdown released everything (same rule as the hook's OnLoaded callback).
    auto* loader = s_runningActive.load(std::memory_order_relaxed) ? RED4ext::ResourceLoader::Get() : nullptr;
    if (loader)
        token = loader->FindToken(g_moonPath);

    std::erase_if(g_moonTokens,
        [](const auto& t) { return !t.instance || t.GetUseCount() <= 1; });

    if (!token.instance || !token.instance->IsLoaded())
        return;
    const bool tracked = std::any_of(g_moonTokens.begin(), g_moonTokens.end(),
        [&](const auto& t) { return t.instance == token.instance; });
    if (tracked)
        return;

    {
        std::lock_guard<RED4ext::SharedSpinLock> tokGuard(token.instance->lock);
        const auto& original = token.instance->resource;
        const bool known = std::any_of(g_originalMoonResources.begin(), g_originalMoonResources.end(),
            [&](const auto& r) { return r.instance == original.instance; });
        if (original.instance && !known)
            g_originalMoonResources.push_back(original);
    }

    g_moonTokens.push_back(token);
    if (s_sdk)
        s_sdk->logger->InfoF(s_handle, "[Hook] Moon token found in loader cache token=0x%p",
            static_cast<void*>(token.instance));
}

// ─── Hook detour ─────────────────────────────────────────────────────────────

static uintptr_t Hook_IssueLoadingRequest(
    RED4ext::ResourceLoader*                      aThis,
    RED4ext::SharedPtr<RED4ext::ResourceToken<>>& aOut,
    const RED4ext::ResourceRequest&               aRequest)
{
    auto result = s_originalLoadByRequest(aThis, aOut, aRequest);

    const bool running = s_runningActive.load(std::memory_order_relaxed);
    if (!running)
        s_preRunningLoadCount.fetch_add(1, std::memory_order_relaxed);

    // Probe for AtmosphereAreaSettings; gated to Running state (see s_runningActive).
    if (aOut.instance && running)
    {
        if (aOut.instance->IsLoaded())
        {
            LuminosityPatch::TryRegisterToken(aOut);
        }
        else
        {
            aOut.instance->OnLoaded(
                [token = aOut](RED4ext::Handle<RED4ext::CResource>&)
                {
                    // A load that finishes after Shutdown must not re-acquire references
                    // that OnShutdownEnter already released.
                    if (s_runningActive.load(std::memory_order_relaxed))
                        LuminosityPatch::TryRegisterToken(token);
                });
        }
    }

    return result;
}

// ─── Attach / Detach ─────────────────────────────────────────────────────────

void AttachHooks(const RED4ext::v1::Sdk* aSdk, RED4ext::v1::PluginHandle aHandle)
{
    s_sdk    = aSdk;
    s_handle = aHandle;

    g_moonPath = RED4ext::ResourcePath(kMoonTexturePath);

    RED4ext::UniversalRelocFunc<IssueLoadingRequest_t> relocFunc(
        RED4ext::Detail::AddressHashes::ResourceLoader_IssueLoadingRequest);
    s_hookTargetByRequest = reinterpret_cast<void*>(static_cast<IssueLoadingRequest_t>(relocFunc));

    if (!s_hookTargetByRequest)
        aSdk->logger->Error(aHandle, "[Hook] IssueLoadingRequest address lookup returned null.");
    else
    {
        aSdk->hooking->Attach(aHandle, s_hookTargetByRequest,
            reinterpret_cast<void*>(&Hook_IssueLoadingRequest),
            reinterpret_cast<void**>(&s_originalLoadByRequest));
        aSdk->logger->InfoF(aHandle, "[Hook] Attached at 0x%p (moon hash 0x%016llX)",
            s_hookTargetByRequest, static_cast<uint64_t>(g_moonPath));
    }
}

void DetachHooks(const RED4ext::v1::Sdk* aSdk, RED4ext::v1::PluginHandle aHandle)
{
    if (s_hookTargetByRequest)
    {
        aSdk->hooking->Detach(aHandle, s_hookTargetByRequest);
        s_hookTargetByRequest   = nullptr;
        s_originalLoadByRequest = nullptr;
    }

    // Everything should already have been released in ReleaseMoonResources() at Shutdown.
    // Anything left was acquired later.  The engine is torn down by now, so dropping the
    // last reference would run resource destructors against freed systems; leak it instead.
    {
        std::lock_guard<std::mutex> guard(g_moonTokensMutex);
        if (!g_moonTokens.empty())
            new std::vector<RED4ext::SharedPtr<RED4ext::ResourceToken<>>>(std::move(g_moonTokens));
        if (!g_originalMoonResources.empty())
            new std::vector<RED4ext::Handle<RED4ext::CResource>>(std::move(g_originalMoonResources));
    }
    for (auto& r : g_phaseResources)
    {
        if (r.instance)
            new RED4ext::Handle<RED4ext::CResource>(std::move(r));
    }
}

void ReleaseMoonResources()
{
    {
        std::lock_guard<std::mutex> guard(g_moonTokensMutex);
        g_moonTokens.clear();
        g_originalMoonResources.clear();
    }
    for (auto& r : g_phaseResources) r.Reset();
    if (s_sdk) s_sdk->logger->Info(s_handle, "[Hook] Moon tokens and phase resources released.");
}

bool IsMoonTokenCaptured()
{
    std::lock_guard<std::mutex> guard(g_moonTokensMutex);
    SyncMoonTokensLocked();
    return !g_moonTokens.empty();
}

void SetRunningState(bool aRunning)
{
    s_runningActive.store(aRunning, std::memory_order_relaxed);
    if (!s_sdk) return;
    if (aRunning)
    {
        const int32_t count = s_preRunningLoadCount.exchange(0, std::memory_order_relaxed);
        s_sdk->logger->InfoF(s_handle, "[Hook] Running active (%d pre-Running loads).", count);
    }
    else
    {
        s_sdk->logger->Info(s_handle, "[Hook] Shutdown.");
    }
}

void SwapMoonTexture(int32_t phase)
{
    // Eagerly capture g_phaseResources for every phase that is already loaded,
    // before any swap loop overwrites a moon token's resource field.
    //
    // Root cause guarded against: overwriting a token's resource field drops its
    // reference to the old texture.  If that was the last strong reference, the texture
    // is freed while ArchiveXL (or the sky renderer) may still point at it, crashing
    // ~30 min later when a GC pass or scene transition walks the freed address.
    //
    // g_phaseResources[i] holds one strong reference per phase texture, so swaps never
    // free one.  g_originalMoonResources does the same for moon.xbm.
    for (int32_t i = 0; i < kPhaseCount; ++i)
    {
        if (!g_phaseResources[i].instance && g_phaseTokens[i].instance && g_phaseTokens[i].instance->IsLoaded())
            g_phaseResources[i] = g_phaseTokens[i].instance->resource;
    }

    // Fallback: phase texture was not yet loaded when the capture loop ran.
    if (!g_phaseResources[phase].instance)
    {
        auto& tok = g_phaseTokens[phase];
        if (!tok.instance)
        {
            if (s_sdk) s_sdk->logger->WarnF(s_handle, "[Swap] Phase %d token not preloaded.", phase);
            return;
        }
        if (!tok.instance->IsLoaded())
            tok.instance->Fetch();
        if (!tok.instance->IsLoaded())
        {
            if (s_sdk) s_sdk->logger->WarnF(s_handle, "[Swap] Phase %d texture failed to load.", phase);
            return;
        }
        g_phaseResources[phase] = tok.instance->resource;
    }

    // Rewrite every tracked moon token's resource to the requested phase.
    size_t swapped = 0;
    size_t tracked = 0;
    {
        std::lock_guard<std::mutex> guard(g_moonTokensMutex);
        SyncMoonTokensLocked();
        if (g_moonTokens.empty())
        {
            if (s_sdk) s_sdk->logger->Warn(s_handle, "[Swap] No moon token captured yet.");
            return;
        }

        for (auto& token : g_moonTokens)
        {
            std::lock_guard<RED4ext::SharedSpinLock> tokGuard(token.instance->lock);
            if (token.instance->resource.instance == g_phaseResources[phase].instance)
                continue;
            token.instance->resource = g_phaseResources[phase];
            ++swapped;
        }
        tracked = g_moonTokens.size();
    }

    if (s_sdk)
        s_sdk->logger->InfoF(s_handle,
            "[Swap] phase %d applied to %zu/%zu tracked moon tokens (res=0x%p)",
            phase, swapped, tracked,
            static_cast<void*>(g_phaseResources[phase].instance));
}

} // namespace LunarPhases
