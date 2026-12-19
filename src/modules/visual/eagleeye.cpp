#include "eagleeye.hpp"
#include "core/TerrainBuild.hpp"
#include "core/memory/Hooks.hpp"

#include <bedrocktools/sdk/Memory.hpp>
#include <bedrocktools/sdk/Types.hpp>
#include <bedrocktools/sdk/render/Block.hpp>
#include <bedrocktools/memory/Signatures.hpp>
#include "core/Runtime.hpp"
#include "launcher/OverlayBridge.hpp"
#include <pl/ModMenu.hpp>

#include <android/log.h>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string_view>

namespace {

using BlockPosRaw = bedrocktools::sdk::BlockPos;
using BlockSourceGetBlockFn = const void* (*)(void*, const BlockPosRaw*, int32_t);

std::atomic_bool g_enabled{false};
// Set when a glass block has just been captured, so chunks get rebuilt once.
std::atomic_bool g_glassRebuildPending{false};

bedrocktools::hooks::Handle g_getBlockHook = nullptr;
BlockSourceGetBlockFn g_getBlockOriginal = nullptr;

using FaceFn = void (*)(void*, void*, const void*, const void*, const void*);
struct FaceHook {
    bedrocktools::hooks::Handle handle = nullptr;
    FaceFn original = nullptr;
    std::atomic_bool logged{false};
};
FaceHook g_faceHooks[6];
std::atomic_bool g_getBlockLogged{false};

void xlog(const char* msg) {
    __android_log_print(ANDROID_LOG_INFO, "BedrockTools", "EagleEye: %s", msg);
}

std::string_view stripNamespace(std::string_view name) {
    constexpr std::string_view prefix = "minecraft:";
    if (name.starts_with(prefix)) name.remove_prefix(prefix.size());
    return name;
}

// Ores and other blocks we must NEVER hide, even if a name below would
// otherwise match (e.g. "deepslate_diamond_ore" contains "deepslate").
bool isProtectedOre(std::string_view name) {
    constexpr std::array<std::string_view, 17> keep = {
        "ore", "ancient_debris", "chest", "barrel", "shulker_box", "spawner",
        "diamond_block", "emerald_block", "gold_block", "iron_block",
        "netherite_block", "raw_iron_block", "raw_gold_block",
        "raw_copper_block", "lit_redstone_ore", "deepslate_lapis_ore",
        "amethyst_cluster",
    };
    for (auto k : keep) {
        if (name.find(k) != std::string_view::npos) return true;
    }
    return false;
}

bool shouldHide(std::string_view rawName) {
    if (rawName.find(':') != std::string_view::npos && !rawName.starts_with("minecraft:")) return false;
    const auto name = stripNamespace(rawName);
    if (isProtectedOre(name)) return false;

    // Terrain "filler" that gets turned into glass.
    if (name == "stone" || name == "andesite" || name == "diorite" || name == "granite"
        || name == "cobblestone" || name == "mossy_cobblestone" || name == "blackstone"
        || name == "basalt" || name == "tuff" || name == "calcite") {
        return true;
    }
    if (name == "dirt" || name == "grass_block" || name == "podzol" || name == "mycelium"
        || name == "coarse_dirt" || name == "end_stone") {
        return true;
    }
    if (name == "deepslate" || name == "cobbled_deepslate" || name == "polished_deepslate") {
        return true;
    }
    if (name == "netherrack" || name == "crimson_nylium" || name == "warped_nylium"
        || name == "soul_sand" || name == "soul_soil") {
        return true;
    }
    if (name == "sand" || name == "red_sand" || name == "gravel") {
        return true;
    }
    return false;
}

// Air and glass blocks captured from real lookups. The SDK has no block-registry
// lookup, so the glass block is grabbed the first time one is drawn (place one
// glass block near you once per game session). Until then hidden blocks simply
// disappear (classic eagleeye); once glass is known they turn into glass instead.
std::atomic<const void*> g_airBlock{nullptr};
std::atomic<const void*> g_glassBlock{nullptr};     // minecraft:glass (preferred)
std::atomic<const void*> g_glassFallback{nullptr};  // any other full glass block

const void* pickGlass() {
    if (const void* g = g_glassBlock.load(std::memory_order_relaxed)) return g;
    return g_glassFallback.load(std::memory_order_relaxed);
}

void captureGlass(const void* block, std::string_view name) {
    if (name == "minecraft:glass") {
        if (g_glassBlock.exchange(block, std::memory_order_relaxed) != block) {
            xlog("glass block captured -> hidden blocks become glass");
            g_glassRebuildPending.store(true, std::memory_order_relaxed);
        }
        return;
    }
    // Stained / tinted glass blocks (but not panes) work as a fallback.
    if (name.starts_with("minecraft:") && name.ends_with("glass") && !name.ends_with("_pane")) {
        if (!g_glassFallback.load(std::memory_order_relaxed)) {
            g_glassFallback.store(block, std::memory_order_relaxed);
            xlog("fallback glass block captured (stained/tinted)");
            g_glassRebuildPending.store(true, std::memory_order_relaxed);
        }
    }
}

// What the mesher sees for a block while chunks are built. Hidden blocks look
// like glass (or air before glass is known) to their neighbours, so ores next
// to hidden stone still get their faces drawn, and glass never draws faces
// against other glass.
const void* filterBlock(const void* block, bool meshThreadOnly) {
    if (!block || !g_enabled.load(std::memory_order_relaxed)) return block;
    if (meshThreadOnly && !bedrocktools::core::terrain::current()) return block;

    const auto name = static_cast<const bedrocktools::sdk::Block*>(block)->fullNameView();
    if (name.empty() || name.size() > 256) return block;
    if (name == "minecraft:air") {
        g_airBlock.store(block, std::memory_order_relaxed);
        return block;
    }
    captureGlass(block, name);
    if (!shouldHide(name)) return block;
    if (const void* glass = pickGlass()) return glass;
    const void* air = g_airBlock.load(std::memory_order_relaxed);
    return air ? air : block;
}

const void* getBlockForTessellationDetour(void* region, const BlockPosRaw* pos, int32_t layer) {
    const void* block = g_getBlockOriginal ? g_getBlockOriginal(region, pos, layer) : nullptr;
    if (!g_getBlockLogged.exchange(true, std::memory_order_relaxed)) xlog("getBlockForTessellation hook is being called");
    return filterBlock(block, false);
}

// Generic BlockSource::getBlock. Only altered while a chunk mesh is being
// built (terrain::current() is set), so collision and gameplay are untouched.
using GenericGetBlockFn = void* (*)(void*, const BlockPosRaw&);
GenericGetBlockFn g_genericGetBlockOriginal = nullptr;
bedrocktools::hooks::Handle g_genericGetBlockHook = nullptr;
std::atomic_bool g_genericLogged{false};

void* genericGetBlockDetour(void* region, const BlockPosRaw& pos) {
    void* block = g_genericGetBlockOriginal ? g_genericGetBlockOriginal(region, pos) : nullptr;
    if (!g_genericLogged.exchange(true, std::memory_order_relaxed)) xlog("generic getBlock hook is being called");
    return const_cast<void*>(filterBlock(block, true));
}

// BlockTessellator::tessellateInWorld(this, Tessellator&, const Block&, const BlockPos&, bool, bool)
// This is where a block starts being drawn. If it is a hidden block and a glass
// block is known, the glass block is drawn in its place, so the game itself
// picks glass's see-through render layer. All registers are forwarded untouched.
using BlockInWorldFn = uint64_t (*)(void*, void*, const void*, void*, uint64_t, uint64_t, uint64_t, uint64_t,
                                    double, double, double, double, double, double, double, double);
BlockInWorldFn g_blockInWorldOriginal = nullptr;
bedrocktools::hooks::Handle g_blockInWorldHook = nullptr;
std::atomic_bool g_blockInWorldLogged{false};

uint64_t blockInWorldDetour(void* a0, void* a1, const void* block, void* a3,
                            uint64_t a4, uint64_t a5, uint64_t a6, uint64_t a7,
                            double f0, double f1, double f2, double f3,
                            double f4, double f5, double f6, double f7) {
    if (!g_blockInWorldLogged.exchange(true, std::memory_order_relaxed)) xlog("tessellateInWorld hook is being called");
    if (g_enabled.load(std::memory_order_relaxed) && block) {
        const auto name = static_cast<const bedrocktools::sdk::Block*>(block)->fullNameView();
        if (!name.empty() && name.size() <= 256) {
            captureGlass(block, name);
            if (shouldHide(name)) {
                if (const void* glass = pickGlass()) {
                    static std::atomic_bool logged{false};
                    if (!logged.exchange(true, std::memory_order_relaxed)) xlog("drawing hidden blocks as GLASS");
                    block = glass;
                }
            }
        }
    }
    return g_blockInWorldOriginal(a0, a1, block, a3, a4, a5, a6, a7, f0, f1, f2, f3, f4, f5, f6, f7);
}

// Skip drawing every face of a hidden block. This is the reliable part of
// EagleEye: it hooks the per-face tessellation functions that Connected Glass
// already uses successfully.
template <size_t I>
void faceDetour(void* tess, void* meshTess, const void* block, const void* position, const void* texture) {
    auto& hook = g_faceHooks[I];
    if (!hook.logged.exchange(true, std::memory_order_relaxed)) xlog("face hook is being called");
    if (g_enabled.load(std::memory_order_relaxed) && block) {
        const auto name = static_cast<const bedrocktools::sdk::Block*>(block)->fullNameView();
        if (!name.empty() && name.size() <= 256) {
            captureGlass(block, name);
            // A hidden block only gets here un-replaced while no glass is known
            // (or if the tessellateInWorld hook is missing): then it is skipped.
            if (shouldHide(name)) return;
        }
    }
    if (hook.original) hook.original(tess, meshTess, block, position, texture);
}

constexpr std::array<bedrocktools::memory::SignatureId, 6> kFaceSigs = {
    bedrocktools::memory::SignatureId::BlockTessellatorTessellateFaceDown,
    bedrocktools::memory::SignatureId::BlockTessellatorTessellateFaceUp,
    bedrocktools::memory::SignatureId::BlockTessellatorTessellateFaceNorth,
    bedrocktools::memory::SignatureId::BlockTessellatorTessellateFaceSouth,
    bedrocktools::memory::SignatureId::BlockTessellatorTessellateFaceWest,
    bedrocktools::memory::SignatureId::BlockTessellatorTessellateFaceEast,
};
constexpr std::array<FaceFn, 6> kFaceDetours = {
    &faceDetour<0>, &faceDetour<1>, &faceDetour<2>, &faceDetour<3>, &faceDetour<4>, &faceDetour<5>,
};

constexpr const char* kButtonId = "bedrocktools.EagleEye.Button";

// Same keycap look as the Freelook overlay button.
// Off: a solid block with a dark gem hidden inside.
constexpr const char* kEagleEyeOffSvg = R"svg(<svg viewBox="0 0 512 512" xmlns="http://www.w3.org/2000/svg">
<path fill="#000000" d="M23 0h466v23h-466ZM0 23h47v24h-47ZM465 23h47v24h-47ZM0 47h23v23h-23ZM489 47h23v23h-23ZM0 70h23v23h-23ZM489 70h23v23h-23ZM0 93h23v279h-23ZM489 93h23v279h-23ZM0 372h23v24h-23ZM489 372h23v24h-23ZM0 396h23v23h-23ZM489 396h23v23h-23ZM0 419h23v23h-23ZM489 419h23v23h-23ZM0 442h23v23h-23ZM489 442h23v23h-23ZM0 465h47v24h-47ZM465 465h47v24h-47ZM23 489h466v23h-466Z"/>
<path fill="#686868" d="M47 23h418v24h-418ZM23 47h466v23h-466ZM23 70h70v23h-70ZM419 70h70v23h-70ZM23 93h47v279h-47ZM442 93h47v279h-47ZM23 372h70v24h-70ZM419 372h70v24h-70ZM23 396h466v23h-466ZM47 419h418v23h-418Z"/>
<path fill="#808080" d="M93 70h326v23h-326ZM70 93h372v279h-372ZM93 372h326v24h-326Z"/>
<path fill="#505051" d="M23 419h24v23h-24ZM23 442h24v23h-24Z"/>
<path fill="#121213" d="M465 419h24v23h-24ZM465 442h24v23h-24Z"/>
<path fill="#39393C" d="M47 442h418v23h-418ZM47 465h418v24h-418Z"/>
<g>
<path fill="none" stroke="#000000" stroke-width="24" d="M171 147H341V317H171Z"/>
<path fill="#000000" d="M256 183L305 232L256 281L207 232Z"/>
</g>
</svg>)svg";
// On (pressed): the block turns see-through (dashed) and the ore shines.
constexpr const char* kEagleEyeOnSvg = R"svg(<svg viewBox="0 0 512 512" xmlns="http://www.w3.org/2000/svg">
<path fill="#000000" d="M23 23h466v24h-466ZM0 47h47v23h-47ZM465 47h47v23h-47ZM0 70h23v23h-23ZM489 70h23v23h-23ZM0 93h23v23h-23ZM489 93h23v23h-23ZM0 116h23v280h-23ZM489 116h23v280h-23ZM0 396h23v23h-23ZM489 396h23v23h-23ZM0 419h23v23h-23ZM489 419h23v23h-23ZM0 442h23v23h-23ZM489 442h23v23h-23ZM0 465h47v24h-47ZM465 465h47v24h-47ZM23 489h466v23h-466Z"/>
<path fill="#A8A8A8" d="M47 47h418v23h-418ZM23 70h466v23h-466ZM23 93h70v23h-70ZM419 93h70v23h-70ZM23 116h47v280h-47ZM442 116h47v280h-47ZM23 396h70v23h-70ZM419 396h70v23h-70ZM23 419h466v23h-466ZM47 442h418v23h-418Z"/>
<path fill="#808080" d="M93 93h326v23h-326ZM70 116h372v280h-372ZM93 396h326v23h-326Z"/>
<path fill="#505051" d="M23 442h24v23h-24Z"/>
<path fill="#121213" d="M465 442h24v23h-24Z"/>
<path fill="#39393C" d="M47 465h418v24h-418Z"/>
<g transform="translate(0 23)">
<path fill="none" stroke="#E6E6E6" stroke-width="24" stroke-dasharray="34 22" d="M171 147H341V317H171Z"/>
<path fill="#2EE6D6" d="M256 183L305 232L256 281L207 232Z"/>
<path fill="#FFFFFF" d="M238 224L254 204L270 220L254 240Z"/>
</g>
</svg>)svg";

}

EagleEyeModule::EagleEyeModule()
    : Module("EagleEye", "Tap the on-screen X button to turn stone, dirt and other filler blocks into glass so ores show through.") {
}

EagleEyeModule::~EagleEyeModule() {
    g_enabled.store(false, std::memory_order_relaxed);
    bedrocktools::launcher::setEagleEyeOverlayVisible(false);
    pl::modmenu::unregisterButton(kButtonId);
}

bool EagleEyeModule::wantActive() const {
    // Off by default: turning the module on only shows the X button, and
    // pressing it turns eagleeye on. If the button could not be registered at
    // all, eagleeye follows the module switch so it never gets stuck "off".
    return m_hooked && enabled
        && (m_buttonActive.load(std::memory_order_acquire) || !m_buttonRegistered);
}

// Applies "module enabled + button state" to the render hooks and rebuilds
// the chunks if the effective state changed.
void EagleEyeModule::syncActive() {
    const bool want = wantActive();
    if (g_enabled.exchange(want, std::memory_order_acq_rel) != want) {
        xlog(want ? "eagleeye ACTIVE" : "eagleeye inactive");
        bedrocktools::core::terrain::requestRebuild();
    }
}

// Overlay button, registered the same way as Freelook's (managed by the
// launcher through launcher::OverlayBridge: shown only while the module is on,
// draggable position, remembered between sessions).
void EagleEyeModule::updateButton() {
    if (m_buttonRegistered) {
        bedrocktools::launcher::setEagleEyeOverlayVisible(enabled);
        return;
    }
    m_buttonRegistered = pl::modmenu::ButtonBuilder(kButtonId, "EagleEye")
        .moduleId(moduleId)
        .modId(bedrocktools::core::Runtime::get().modId())
        .label("X")
        .behavior(pl::modmenu::ButtonBehavior::Toggle)
        .defaultVisible(true)
        .stylePreset(pl::modmenu::ButtonStylePreset::Keycap)
        .styleColors(0x00000001, 0x00000001, 0x00000001)
        .sizeScale(1.0f, 1.0f)
        .svgIcon(kEagleEyeOffSvg)
        .activeSvgIcon(kEagleEyeOnSvg)
        .onEvent([this](std::string_view, pl::modmenu::ButtonEvent event, float value) {
            if (event == pl::modmenu::ButtonEvent::StateChanged) {
                if (!enabled && value <= 0.5f) return;  // late "released" event after the module was turned off
                m_buttonActive.store(value > 0.5f, std::memory_order_release);
                m_buttonUsed.store(true, std::memory_order_release);
                m_stateDirty.store(true, std::memory_order_release);  // applied in onFrame
            }
        })
        .registerButton();
    bedrocktools::launcher::setEagleEyeOverlayVisible(enabled && m_buttonRegistered);
}

void EagleEyeModule::onMenuRegistered() {
    updateButton();
}

void EagleEyeModule::installHooks() {
    if (m_hooked) return;

    if (!bedrocktools::core::terrain::install()) {
        xlog("terrain::install failed (RenderChunkGeometryBuild / SetAllDirty signature not found) - chunks will not auto-rebuild");
    }

    int faceCount = 0;
    for (size_t i = 0; i < kFaceSigs.size(); ++i) {
        if (g_faceHooks[i].handle) { ++faceCount; continue; }
        const uintptr_t address = bedrocktools::memory::resolve(kFaceSigs[i]);
        if (!address) { xlog("face signature not found"); continue; }
        g_faceHooks[i].handle = bedrocktools::hooks::install(
            reinterpret_cast<void*>(address), reinterpret_cast<void*>(kFaceDetours[i]),
            reinterpret_cast<void**>(&g_faceHooks[i].original));
        if (g_faceHooks[i].handle) ++faceCount; else xlog("face hook install failed");
    }

    // Make hidden blocks look like glass (or air) to neighbouring blocks, so ores
    // next to hidden stone get their faces drawn.
    if (!g_getBlockHook) {
        const uintptr_t address = bedrocktools::memory::resolve(
            bedrocktools::memory::SignatureId::BlockSourceGetBlockForTessellation);
        if (!address) {
            xlog("getBlockForTessellation signature not found (or matched twice)");
        } else {
            g_getBlockHook = bedrocktools::hooks::install(
                reinterpret_cast<void*>(address), reinterpret_cast<void*>(getBlockForTessellationDetour),
                reinterpret_cast<void**>(&g_getBlockOriginal));
            if (!g_getBlockHook) xlog("getBlock hook install failed");
        }
    }

    if (!g_genericGetBlockHook) {
        const uintptr_t address = bedrocktools::memory::resolve(bedrocktools::memory::SignatureId::BlockSourceGetBlock);
        if (!address) {
            xlog("BlockSource::getBlock signature not found (or matched twice)");
        } else {
            g_genericGetBlockHook = bedrocktools::hooks::install(
                reinterpret_cast<void*>(address), reinterpret_cast<void*>(genericGetBlockDetour),
                reinterpret_cast<void**>(&g_genericGetBlockOriginal));
            if (!g_genericGetBlockHook) xlog("generic getBlock hook install failed");
        }
    }

    if (!g_blockInWorldHook) {
        const uintptr_t address = bedrocktools::memory::resolve(
            bedrocktools::memory::SignatureId::BlockTessellatorTessellateBlockInWorld);
        if (!address) {
            xlog("tessellateInWorld signature not found (or matched twice) - glass mode unavailable, blocks will just hide");
        } else {
            g_blockInWorldHook = bedrocktools::hooks::install(
                reinterpret_cast<void*>(address), reinterpret_cast<void*>(blockInWorldDetour),
                reinterpret_cast<void**>(&g_blockInWorldOriginal));
            if (!g_blockInWorldHook) xlog("tessellateInWorld hook install failed - glass mode unavailable");
        }
    }

    char buf[192];
    snprintf(buf, sizeof(buf), "installed %d/6 face hooks, tess getBlock %s, generic getBlock %s, inWorld %s", faceCount,
             g_getBlockHook ? "ok" : "missing", g_genericGetBlockHook ? "ok" : "missing",
             g_blockInWorldHook ? "ok" : "missing");
    xlog(buf);

    m_hooked = faceCount > 0 || g_getBlockHook != nullptr || g_genericGetBlockHook != nullptr;
}

void EagleEyeModule::onInit() {
    updateButton();
}

void EagleEyeModule::onEnable() {
    updateButton();
    if (!m_hooked) installHooks();
    syncActive();
    bedrocktools::launcher::setEagleEyeOverlayVisible(m_buttonRegistered);
}

void EagleEyeModule::onFrame() {
    // Button presses are applied here, on the frame thread.
    if (m_stateDirty.exchange(false, std::memory_order_acq_rel)) syncActive();
    // A glass block was just captured: rebuild once so chunks meshed before that
    // moment (hidden blocks simply removed) are redone with glass.
    if (g_enabled.load(std::memory_order_relaxed)
        && g_glassRebuildPending.exchange(false, std::memory_order_relaxed)) {
        bedrocktools::core::terrain::requestRebuild();
    }
}

void EagleEyeModule::onDisable() {
    // Release the overlay button (so it is not left "pressed") and hide it.
    if (m_buttonActive.exchange(false, std::memory_order_acq_rel)) bedrocktools::launcher::resetEagleEyeOverlay();
    m_buttonUsed.store(false, std::memory_order_release);
    bedrocktools::launcher::setEagleEyeOverlayVisible(false);
    syncActive();
}
