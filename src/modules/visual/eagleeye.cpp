#include "eagleeye.hpp"
#include "core/TerrainBuild.hpp"
#include "core/memory/Hooks.hpp"
#include "core/WorldRenderPass.hpp"
#include "core/RenderState.hpp"
#include <bedrocktools/sdk/Offsets.hpp>

#include <bedrocktools/sdk/Memory.hpp>
#include <bedrocktools/sdk/Types.hpp>
#include <bedrocktools/sdk/render/Block.hpp>
#include <bedrocktools/sdk/world/BlockSource.hpp>
#include <bedrocktools/memory/Signatures.hpp>
#include "core/Runtime.hpp"
#include "launcher/OverlayBridge.hpp"
#include <pl/ModMenu.hpp>

#include <GLES3/gl3.h>
#include <android/log.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cmath>
#include <cstring>
#include <limits>
#include <mutex>
#include <unordered_map>
#include <vector>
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
std::atomic<const void*> g_waterBlock{nullptr};
std::atomic<const void*> g_redGlassBlock{nullptr};

const void* filterBlock(void* region, const void* block, bool meshThreadOnly) {
    if (!block || !g_enabled.load(std::memory_order_relaxed)) return block;
    if (meshThreadOnly && !bedrocktools::core::terrain::current()) return block;

    const auto name = static_cast<const bedrocktools::sdk::Block*>(block)->fullNameView();
    if (name.empty() || name.size() > 256) return block;
    if (name == "minecraft:air") {
        g_airBlock.store(block, std::memory_order_relaxed);
        return block;
    }
    captureGlass(block, name);
    // Captured in any dimension, because the Nether has no water to capture.
    if (name == "minecraft:water") g_waterBlock.store(block, std::memory_order_relaxed);

    if (name == "minecraft:red_stained_glass") g_redGlassBlock.store(block, std::memory_order_relaxed);

    const bool lava = name == "minecraft:lava" || name == "minecraft:flowing_lava";
    const bool fire = name == "minecraft:fire" || name == "minecraft:soul_fire";
    // Visual only, Nether (dimension 1) only.
    if ((lava || fire) && region &&
        static_cast<bedrocktools::sdk::BlockSource*>(region)->dimensionId() == 1) {
        const void* swap = (lava ? g_waterBlock : g_redGlassBlock).load(std::memory_order_relaxed);
        return swap ? swap : block;
    }
    if (!shouldHide(name)) return block;
    if (const void* glass = pickGlass()) return glass;
    const void* air = g_airBlock.load(std::memory_order_relaxed);
    return air ? air : block;
}

const void* getBlockForTessellationDetour(void* region, const BlockPosRaw* pos, int32_t layer) {
    const void* block = g_getBlockOriginal ? g_getBlockOriginal(region, pos, layer) : nullptr;
    if (!g_getBlockLogged.exchange(true, std::memory_order_relaxed)) xlog("getBlockForTessellation hook is being called");
    return filterBlock(region, block, false);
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
    return const_cast<void*>(filterBlock(region, block, true));
}

// ---------------------------------------------------------------------------
// Ore highlight. While chunks are meshed every ore position is remembered; each
// frame the nearest ones are outlined with thick coloured boxes, so ores stay
// easy to spot from far away.
// ---------------------------------------------------------------------------
std::atomic_bool g_oreHighlight{true};
std::atomic_int g_oreRange{0};  // 0 = no limit
std::atomic<float> g_oreThickness{8.0f};

struct OreEntry {
    int x, y, z;
    std::uint32_t color;  // 0xAARRGGBB
};
std::mutex g_oreMutex;
std::unordered_map<std::uint64_t, OreEntry> g_ores;
constexpr std::size_t kMaxOres = 20000;
constexpr std::size_t kMaxDrawnOres = 200;
constexpr std::size_t kLinesPerBatch = 512;

std::uint64_t orePackKey(int x, int y, int z) {
    return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(x) & 0x3FFFFFF) << 38) |
           (static_cast<std::uint64_t>(static_cast<std::uint32_t>(z) & 0x3FFFFFF) << 12) |
           (static_cast<std::uint64_t>(static_cast<std::uint32_t>(y + 2048) & 0xFFF));
}

// 0 = not an ore.
std::uint32_t oreColor(std::string_view fullName) {
    const auto name = stripNamespace(fullName);
    if (!(name.ends_with("_ore") || name == "ancient_debris")) return 0;
    const auto has = [&](std::string_view part) { return name.find(part) != std::string_view::npos; };
    if (has("diamond")) return 0xFF40E8FF;
    if (has("emerald")) return 0xFF30FF60;
    if (has("gold")) return 0xFFFFD700;
    if (has("iron")) return 0xFFFFC890;
    if (has("coal")) return 0xFFC0C0C0;
    if (has("redstone")) return 0xFFFF2020;
    if (has("lapis")) return 0xFF3C5AFF;
    if (has("copper")) return 0xFFFF8040;
    if (has("quartz")) return 0xFFFFFFFF;
    if (has("debris")) return 0xFFC07038;
    return 0xFFFF40FF;
}

void recordOre(std::string_view name, const void* position) {
    if (!position) return;
    const std::uint32_t color = oreColor(name);
    if (!color) return;
    const auto* pos = static_cast<const BlockPosRaw*>(position);
    // Sanity check, in case the pointer is not a BlockPos after all.
    if (pos->x < -30000000 || pos->x > 30000000 || pos->z < -30000000 || pos->z > 30000000 ||
        pos->y < -128 || pos->y > 512) return;
    const std::uint64_t key = orePackKey(pos->x, pos->y, pos->z);
    const std::lock_guard lock(g_oreMutex);
    if (g_ores.size() >= kMaxOres && g_ores.find(key) == g_ores.end()) return;
    g_ores[key] = OreEntry{pos->x, pos->y, pos->z, color};
}

void clearOres() {
    const std::lock_guard lock(g_oreMutex);
    g_ores.clear();
}

using TessBeginFn = void (*)(void*, void*, int, int, int);
using TessColorFn = void (*)(void*, float, float, float, float);
using TessVertexFn = void (*)(void*, float, float, float);
using RenderMeshFn = void (*)(void*, void*, void*, char*);
TessBeginFn g_tessBegin = nullptr;
TessColorFn g_tessColor = nullptr;
TessVertexFn g_tessVertex = nullptr;
RenderMeshFn g_renderMesh = nullptr;

bool resolveDrawFunctions() {
    using bedrocktools::memory::SignatureId;
    if (!g_tessBegin) g_tessBegin = reinterpret_cast<TessBeginFn>(bedrocktools::memory::resolve(SignatureId::TessellatorBegin));
    if (!g_tessColor) g_tessColor = reinterpret_cast<TessColorFn>(bedrocktools::memory::resolve(SignatureId::TessellatorColor));
    if (!g_tessVertex) g_tessVertex = reinterpret_cast<TessVertexFn>(bedrocktools::memory::resolve(SignatureId::TessellatorVertex));
    if (!g_renderMesh) g_renderMesh = reinterpret_cast<RenderMeshFn>(bedrocktools::memory::resolve(SignatureId::MeshHelpersRenderMeshImmediately2));
    return g_tessBegin && g_tessColor && g_tessVertex && g_renderMesh;
}

float& vecComponent(bedrocktools::sdk::Vec3& v, int index) {
    return index == 0 ? v.x : (index == 1 ? v.y : v.z);
}

void renderOreOverlay(void* levelRenderer, void* screenContext) {
    if (!g_enabled.load(std::memory_order_relaxed) || !g_oreHighlight.load(std::memory_order_relaxed)) return;
    if (!levelRenderer || !screenContext || reinterpret_cast<uintptr_t>(screenContext) < 0x1000) return;
    if (!g_tessBegin || !g_tessColor || !g_tessVertex || !g_renderMesh) return;

    const uintptr_t tessellatorPtr = *reinterpret_cast<uintptr_t*>(
        reinterpret_cast<uintptr_t>(screenContext) + bedrocktools::sdk::offsets::ScreenContext::mTessellator);
    if (tessellatorPtr < 0x1000) return;
    void* tessellator = reinterpret_cast<void*>(tessellatorPtr);

    const uintptr_t lrpPtr = *reinterpret_cast<uintptr_t*>(
        reinterpret_cast<uintptr_t>(levelRenderer) + bedrocktools::sdk::offsets::LevelRenderer::mLevelRendererPlayer);
    if (lrpPtr < 0x1000) return;
    const float camX = *reinterpret_cast<float*>(lrpPtr + bedrocktools::sdk::offsets::LevelRendererPlayer::mCamPos);
    const float camY = *reinterpret_cast<float*>(lrpPtr + bedrocktools::sdk::offsets::LevelRendererPlayer::mCamPos + 4);
    const float camZ = *reinterpret_cast<float*>(lrpPtr + bedrocktools::sdk::offsets::LevelRendererPlayer::mCamPos + 8);

    auto* material = bedrocktools::core::selectionBoxMaterial(reinterpret_cast<void*>(lrpPtr));
    if (!material) return;

    // The nearest ores within range.
    const int rangeSetting = g_oreRange.load(std::memory_order_relaxed);
    const float rangeSq = rangeSetting > 0 ? static_cast<float>(rangeSetting) * static_cast<float>(rangeSetting)
                                           : std::numeric_limits<float>::max();
    struct Near { float distSq; OreEntry ore; };
    std::vector<Near> nearby;
    {
        const std::lock_guard lock(g_oreMutex);
        for (const auto& [key, ore] : g_ores) {
            const float dx = ore.x + 0.5f - camX, dy = ore.y + 0.5f - camY, dz = ore.z + 0.5f - camZ;
            const float distSq = dx * dx + dy * dy + dz * dz;
            if (distSq <= rangeSq) nearby.push_back({distSq, ore});
        }
    }
    const auto byDistance = [](const Near& a, const Near& b) { return a.distSq < b.distSq; };
    if (nearby.size() > kMaxDrawnOres) {
        std::nth_element(nearby.begin(), nearby.begin() + kMaxDrawnOres, nearby.end(), byDistance);
        nearby.resize(kMaxDrawnOres);
    }
    std::sort(nearby.begin(), nearby.end(), byDistance);

    // Drop ores that were mined / replaced: a few are re-checked every frame.
    static std::size_t checkCursor = 0;
    auto* client = bedrocktools::sdk::ClientInstance::current();
    void* region = client ? client->region() : nullptr;
    if (region && g_genericGetBlockOriginal && !nearby.empty()) {
        for (int i = 0; i < 8; ++i) {
            const std::size_t index = checkCursor++ % nearby.size();
            const OreEntry& ore = nearby[index].ore;
            const BlockPosRaw pos{ore.x, ore.y, ore.z};
            const void* block = g_genericGetBlockOriginal(region, pos);
            if (!block) continue;
            const auto name = static_cast<const bedrocktools::sdk::Block*>(block)->fullNameView();
            if (name.empty() || name.size() > 256 || oreColor(name) != 0) continue;
            const std::lock_guard lock(g_oreMutex);
            g_ores.erase(orePackKey(ore.x, ore.y, ore.z));
            nearby[index].ore.color = 0;  // not drawn this frame
        }
    }

    bedrocktools::core::ScopedShaderColor shaderColor(screenContext);
    if (!shaderColor) return;

    // Wider hardware lines where the GPU supports them (many phones clamp to 1px,
    // so the parallel-line beams below do the real work).
    struct LineWidthGuard {
        GLfloat saved = 1.0f;
        bool changed = false;
        explicit LineWidthGuard(float wanted) {
            GLfloat range[2] = {1.0f, 1.0f};
            glGetFloatv(GL_ALIASED_LINE_WIDTH_RANGE, range);
            glGetFloatv(GL_LINE_WIDTH, &saved);
            const float width = std::clamp(wanted, 1.0f, std::max(1.0f, range[1]));
            if (width != saved) { glLineWidth(width); changed = true; }
            glGetError();  // never leave an error behind for the game
        }
        ~LineWidthGuard() { if (changed) glLineWidth(saved); }
    } lineWidthGuard(g_oreThickness.load(std::memory_order_relaxed) * 0.75f);

    using bedrocktools::sdk::Vec3;
    struct Line { Vec3 first; Vec3 second; std::uint32_t color; };
    std::array<Line, kLinesPerBatch> lines;
    std::size_t lineCount = 0;

    const auto flush = [&] {
        if (!lineCount) return;
        g_tessBegin(tessellator, nullptr, 4, static_cast<int>(lineCount * 2), 0);
        std::uint32_t previousColor = 0;
        for (std::size_t i = 0; i < lineCount; ++i) {
            const auto& [first, second, color] = lines[i];
            if (i == 0 || color != previousColor) {
                g_tessColor(tessellator, ((color >> 16) & 0xFF) / 255.0f, ((color >> 8) & 0xFF) / 255.0f,
                            (color & 0xFF) / 255.0f, ((color >> 24) & 0xFF) / 255.0f);
                previousColor = color;
            }
            g_tessVertex(tessellator, first.x - camX, first.y - camY, first.z - camZ);
            g_tessVertex(tessellator, second.x - camX, second.y - camY, second.z - camZ);
        }
        alignas(8) char meshData[bedrocktools::sdk::offsets::OverlayMesh::RenderMeshDataSize]{};
        g_renderMesh(screenContext, tessellator, material, meshData);
        lineCount = 0;
    };
    const auto addLine = [&](Vec3 a, Vec3 b, std::uint32_t color) {
        if (lineCount == lines.size()) flush();
        lines[lineCount++] = {a, b, color};
    };

    const float thickness = g_oreThickness.load(std::memory_order_relaxed);
    for (const auto& entry : nearby) {
        const OreEntry& ore = entry.ore;
        if (!ore.color) continue;
        // Thickness grows with distance so far ores stay visible. Each box edge is
        // drawn as a bundle of parallel lines around the real edge (a thick beam):
        // 3x3 lines for close ores, 2x2 for far ones.
        const float dist = std::sqrt(entry.distSq);
        const float t = thickness <= 0.0f ? 0.0f : std::min(0.30f, thickness * 0.012f * (1.0f + dist / 10.0f));
        const bool denseBeam = dist < 30.0f;
        const float offsets3[3] = {-t, 0.0f, t};
        const float offsets2[2] = {-t, t};
        const float* offsets = denseBeam ? offsets3 : offsets2;
        const int offsetCount = denseBeam ? 3 : 2;
        constexpr float pad = 0.002f;
        const float lo[3] = {ore.x - pad, ore.y - pad, ore.z - pad};
        const float hi[3] = {ore.x + 1.0f + pad, ore.y + 1.0f + pad, ore.z + 1.0f + pad};
        for (int axis = 0; axis < 3; ++axis) {
            const int p = (axis + 1) % 3, q = (axis + 2) % 3;
            for (int cp = 0; cp < 2; ++cp) {
                for (int cq = 0; cq < 2; ++cq) {
                    Vec3 a{}, b{};
                    vecComponent(a, axis) = lo[axis];
                    vecComponent(b, axis) = hi[axis];
                    vecComponent(a, p) = vecComponent(b, p) = cp ? hi[p] : lo[p];
                    vecComponent(a, q) = vecComponent(b, q) = cq ? hi[q] : lo[q];
                    if (t <= 0.0f) {
                        addLine(a, b, ore.color);
                        continue;
                    }
                    for (int ip = 0; ip < offsetCount; ++ip) {
                        for (int iq = 0; iq < offsetCount; ++iq) {
                            Vec3 a2 = a, b2 = b;
                            vecComponent(a2, p) += offsets[ip]; vecComponent(b2, p) += offsets[ip];
                            vecComponent(a2, q) += offsets[iq]; vecComponent(b2, q) += offsets[iq];
                            addLine(a2, b2, ore.color);
                        }
                    }
                }
            }
        }
    }
    flush();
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
            if (g_oreHighlight.load(std::memory_order_relaxed)) recordOre(name, a3);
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
            if (g_oreHighlight.load(std::memory_order_relaxed)) recordOre(name, position);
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
        clearOres();  // re-filled while the chunks are rebuilt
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

void EagleEyeModule::loadConfig(const nlohmann::json& j) {
    Module::loadConfig(j);
    const bool wasOn = oreHighlight;
    oreHighlight = j.value("oreHighlight", oreHighlight);
    oreMaxRange = std::clamp(j.value("oreMaxRange", oreMaxRange), 0, 200);
    oreLineThickness = std::clamp(j.value("oreLineThickness", oreLineThickness), 0.0f, 20.0f);
    g_oreHighlight.store(oreHighlight, std::memory_order_relaxed);
    g_oreRange.store(oreMaxRange, std::memory_order_relaxed);
    g_oreThickness.store(oreLineThickness, std::memory_order_relaxed);
    // Ores are only remembered while this is on, so chunks must be meshed again.
    if (oreHighlight && !wasOn && g_enabled.load(std::memory_order_relaxed)) bedrocktools::core::terrain::requestRebuild();
}

void EagleEyeModule::saveConfig(nlohmann::json& j) {
    Module::saveConfig(j);
    j["oreHighlight"] = oreHighlight;
    j["oreMaxRange"] = oreMaxRange;  // 0 = no limit
    j["oreLineThickness"] = oreLineThickness;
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
    if (resolveDrawFunctions()) bedrocktools::core::worldrender::subscribe(bedrocktools::core::worldrender::Phase::After, renderOreOverlay);
    else xlog("ore highlight: draw functions not found");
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
