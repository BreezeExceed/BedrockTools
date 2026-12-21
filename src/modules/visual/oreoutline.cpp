#include "oreoutline.hpp"
#include "vectorshader.hpp"
#include <bedrocktools/memory/Signatures.hpp>
#include "core/WorldRenderPass.hpp"
#include "core/RenderState.hpp"
#include <bedrocktools/sdk/Memory.hpp>
#include <bedrocktools/sdk/Types.hpp>
#include <bedrocktools/sdk/Offsets.hpp>
#include <bedrocktools/sdk/render/Block.hpp>
#include <bedrocktools/sdk/world/Actor.hpp>
#include <bedrocktools/sdk/world/BlockSource.hpp>
#include <bedrocktools/sdk/world/Chunk.hpp>
#include <bedrocktools/events/EventBus.hpp>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <string_view>
#include <utility>
#include <vector>

// Renders as a filled, translucent glowing box over each ore/debris block (not a wireframe
// outline) using the tessellator's QuadList primitive + the game's selection-box material.
//
// NOTE on "through walls": that material path depth-tests against solid terrain like the
// vanilla block-breaking outline does — there is no exposed depth-ignore toggle in the
// current render SDK, so on its own this will NOT show through un-x-rayed stone. Paired
// with EagleEye (stone/dirt -> glass) it reads clearly at a distance, same as requested
// ("glass x-ray" visibility) — EagleEye removes the occluder, this draws the glow.
// Exposed stuff (caves, already-mined faces) shows it normally either way.

namespace {

using bedrocktools::sdk::BlockPos;
using bedrocktools::sdk::Vec3;

typedef void (*Tessellator_begin_t)(void* tessellator, void* debugCallback, int primitiveMode, int vertexCount, int noIndices);
typedef void (*Tessellator_color_t)(void* tessellator, float r, float g, float b, float a);
typedef void (*Tessellator_vertex_t)(void* tessellator, float x, float y, float z);
typedef void (*MeshHelpers_renderMeshImmediately_t)(void* screenContext, void* tessellator, void* material, char* pad);

OreOutlineModule* g_mod = nullptr;

Tessellator_begin_t                s_tessBegin = nullptr;
Tessellator_color_t                s_tessColor = nullptr;
Tessellator_vertex_t               s_tessVertex = nullptr;
MeshHelpers_renderMeshImmediately_t s_renderMesh = nullptr;

Vec3 g_playerPos{0.f, 0.f, 0.f};

struct OreBox {
    BlockPos pos;
    std::uint32_t color;
};

std::vector<OreBox> g_boxes;
int g_ticksSinceScan = 1000;  // force a scan shortly after enabling

std::string_view stripNamespace(std::string_view name) {
    constexpr std::string_view prefix = "minecraft:";
    if (name.starts_with(prefix)) name.remove_prefix(prefix.size());
    return name;
}

// Matches the TimberVein vein-miner's colour table, just with the alpha byte lowered
// (0x99 ≈ 60%) so the fill reads as a soft glow over the block rather than a solid
// paint-can — and since this overlay pass draws flat colour with no lighting
// multiplication, it stays just as bright in a pitch-black cave as in daylight.
std::uint32_t colorFor(std::string_view rawName) {
    auto name = stripNamespace(rawName);
    constexpr std::array<std::string_view, 4> stripPrefixes = {"deepslate_", "nether_", "lit_", "endstone_"};
    for (auto p : stripPrefixes) {
        if (name.starts_with(p)) { name.remove_prefix(p.size()); break; }
    }

    struct Entry { std::string_view name; std::uint32_t color; };
    static constexpr std::array<Entry, 10> table = {{
        {"coal_ore",       0x99404040},
        {"copper_ore",     0x99D8802E},
        {"iron_ore",       0x99D9AF93},
        {"gold_ore",       0x99FAED4C},
        {"lapis_ore",      0x994A80FF},
        {"redstone_ore",   0x99FF0000},
        {"emerald_ore",    0x9900D93B},
        {"diamond_ore",    0x995CDBD5},
        {"quartz_ore",     0x99FFFFFF},
        {"ancient_debris", 0x99B05A3C},
    }};
    for (const auto& entry : table) {
        if (name == entry.name) return entry.color;
    }
    return 0x99FFFFFF;
}

bool isOreBlock(std::string_view rawName) {
    if (rawName.find(':') != std::string_view::npos && !rawName.starts_with("minecraft:")) return false;
    const auto name = stripNamespace(rawName);
    if (name == "ancient_debris") return true;
    return name.ends_with("_ore");
}

void scanAround(bedrocktools::sdk::Player* player) {
    auto* dimension = player->dimension();
    auto* region = dimension ? dimension->blockSource() : nullptr;
    if (!region) return;

    const BlockPos origin{static_cast<int>(std::floor(g_playerPos.x)), static_cast<int>(std::floor(g_playerPos.y)),
                           static_cast<int>(std::floor(g_playerPos.z))};
    const int reach = std::clamp(g_mod->reachBlocks, 4, 64);
    const int minHeight = region->minHeight();
    const int maxHeight = region->maxHeight();
    if (maxHeight <= minHeight) return;

    const int firstChunkX = (origin.x - reach) >> 4;
    const int lastChunkX  = (origin.x + reach) >> 4;
    const int firstChunkZ = (origin.z - reach) >> 4;
    const int lastChunkZ  = (origin.z + reach) >> 4;
    const int firstSection = std::max(minHeight >> 4, (origin.y - reach) >> 4);
    const int lastSection  = std::min((maxHeight - 1) >> 4, (origin.y + reach) >> 4);

    std::vector<OreBox> found;
    found.reserve(256);

    thread_local std::vector<bool> paletteIsOre;
    thread_local std::vector<std::string_view> paletteName;

    for (int cz = firstChunkZ; cz <= lastChunkZ; ++cz) {
        for (int cx = firstChunkX; cx <= lastChunkX; ++cx) {
            auto* chunk = region->chunk({cx, cz});
            if (!chunk) continue;
            const int chunkMinSection = chunk->min().y >> 4;

            for (int section = firstSection; section <= lastSection; ++section) {
                const auto* storage = chunk->primaryStorage(section - chunkMinSection);
                if (!storage) continue;
                const auto palette = storage->palette();
                if (palette.empty()) continue;
                const auto bits = storage->bitsPerElement();
                if (bits == 0 || bits > 16) continue;  // bits==0 => single uniform block, never ore

                paletteIsOre.assign(palette.size(), false);
                paletteName.assign(palette.size(), {});
                bool anyOre = false;
                for (std::size_t i = 0; i < palette.size(); ++i) {
                    const auto* block = palette[i];
                    if (!block) continue;
                    const auto name = block->fullNameView();
                    if (name.empty() || name.size() > 256) continue;
                    if (isOreBlock(name)) {
                        paletteIsOre[i] = true;
                        paletteName[i] = name;
                        anyOre = true;
                    }
                }
                if (!anyOre) continue;

                const auto words = storage->packedWords();
                const auto perWord = 32 / bits;
                const auto mask = (1u << bits) - 1u;
                if (words.size() < (4096 + perWord - 1) / perWord) continue;

                const int baseX = cx * 16;
                const int baseZ = cz * 16;
                const int baseY = section * 16;

                for (std::size_t index = 0; index < 4096 && found.size() < 1500;) {
                    std::uint32_t packed = words[index / perWord];
                    for (std::size_t slot = 0; slot < perWord && index < 4096; ++slot, ++index, packed >>= bits) {
                        const auto paletteIndex = packed & mask;
                        if (paletteIndex >= paletteIsOre.size() || !paletteIsOre[paletteIndex]) continue;
                        const int lx = static_cast<int>(index >> 8);
                        const int ly = static_cast<int>(index & 15);
                        const int lz = static_cast<int>((index >> 4) & 15);
                        found.push_back({{baseX + lx, baseY + ly, baseZ + lz}, colorFor(paletteName[paletteIndex])});
                        if (found.size() >= 1500) break;
                    }
                }
            }
        }
    }

    g_boxes = std::move(found);
}

void tickCallback(bedrocktools::sdk::Player* player) {
    g_playerPos = player->position();
    if (!g_mod || !g_mod->enabled) return;
    if (++g_ticksSinceScan < std::max(g_mod->rescanTicks, 1)) return;
    g_ticksSinceScan = 0;
    scanAround(player);
}

void renderWorldOverlay(void* _this, void* screenContext) {
    if (!g_mod || !g_mod->enabled) return;
    if (!s_tessBegin || !s_tessColor || !s_tessVertex || !s_renderMesh) return;
    if (!screenContext || reinterpret_cast<std::uintptr_t>(screenContext) < 0x1000) return;

    const auto tessellatorPtr = *(std::uintptr_t*)((std::uintptr_t)screenContext + bedrocktools::sdk::offsets::ScreenContext::mTessellator);
    if (!tessellatorPtr || tessellatorPtr < 0x1000) return;
    void* tessellator = (void*)tessellatorPtr;

    const auto lrpPtr = *(std::uintptr_t*)((std::uintptr_t)_this + bedrocktools::sdk::offsets::LevelRenderer::mLevelRendererPlayer);
    if (!lrpPtr || lrpPtr < 0x1000) return;

    const float camX = *(float*)(lrpPtr + bedrocktools::sdk::offsets::LevelRendererPlayer::mCamPos);
    const float camY = *(float*)(lrpPtr + bedrocktools::sdk::offsets::LevelRendererPlayer::mCamPos + 4);
    const float camZ = *(float*)(lrpPtr + bedrocktools::sdk::offsets::LevelRendererPlayer::mCamPos + 8);

    auto* matInner = bedrocktools::core::selectionBoxMaterial(reinterpret_cast<void*>(lrpPtr));
    if (!matInner) return;

    bedrocktools::core::ScopedShaderColor shaderColor(screenContext);
    if (!shaderColor) return;

    if (g_boxes.empty()) return;

    // PrimitiveMode::QuadList == 1 — confirmed by mappreview.cpp's own emitQuad() usage
    // of the same tessellator; 4 vertices per quad, one s_tessColor() call applies to
    // every vertex emitted after it until changed.
    constexpr int kQuadListPrimitive = 1;

    struct Quad { Vec3 v0, v1, v2, v3; std::uint32_t color; };
    std::array<Quad, 256> quads;
    std::size_t quadCount = 0;

    // With Vector Shader on, ores go only into its mask (solid faces in the ore colour).
    const bool masking = vectorMaskBegin();
    if (masking) vectorMaskEnd();

    const auto drawQuads = [&] {
        if (!quadCount) return;
        if (masking) vectorMaskBegin();
        s_tessBegin(tessellator, nullptr, kQuadListPrimitive, static_cast<int>(quadCount * 4), 0);
        std::uint32_t previousColor = 0;
        for (std::size_t index = 0; index < quadCount; ++index) {
            const auto& q = quads[index];
            if (index == 0 || q.color != previousColor) {
                s_tessColor(tessellator, ((q.color >> 16) & 0xFF) / 255.0f, ((q.color >> 8) & 0xFF) / 255.0f,
                            (q.color & 0xFF) / 255.0f, ((q.color >> 24) & 0xFF) / 255.0f);
                previousColor = q.color;
            }
            s_tessVertex(tessellator, q.v0.x - camX, q.v0.y - camY, q.v0.z - camZ);
            s_tessVertex(tessellator, q.v1.x - camX, q.v1.y - camY, q.v1.z - camZ);
            s_tessVertex(tessellator, q.v2.x - camX, q.v2.y - camY, q.v2.z - camZ);
            s_tessVertex(tessellator, q.v3.x - camX, q.v3.y - camY, q.v3.z - camZ);
        }
        alignas(8) char meshData[bedrocktools::sdk::offsets::OverlayMesh::RenderMeshDataSize]{};
        s_renderMesh(screenContext, tessellator, matInner, meshData);
        if (masking) vectorMaskEnd();
        quadCount = 0;
    };

    const auto addQuad = [&](Vec3 v0, Vec3 v1, Vec3 v2, Vec3 v3, std::uint32_t color) {
        if (quadCount == quads.size()) drawQuads();
        quads[quadCount] = {v0, v1, v2, v3, color};
        ++quadCount;
    };

    // Draws every face twice (both winding orders) so the fill still shows up looking
    // from inside the block too — common when EagleEye has turned the surrounding
    // terrain to glass and the camera ends up very close to / inside the cube bounds.
    // Costs 2x the quads; drop to single-sided by only emitting the first addQuad per
    // face if that overhead matters on a given device.
    const auto addBoxFilled = [&](Vec3 min, Vec3 max, std::uint32_t color) {
        const Vec3 a{min.x, min.y, min.z}, b{max.x, min.y, min.z}, c{max.x, min.y, max.z}, d{min.x, min.y, max.z};
        const Vec3 e{min.x, max.y, min.z}, f{max.x, max.y, min.z}, g{max.x, max.y, max.z}, h{min.x, max.y, max.z};
        const auto face = [&](Vec3 p0, Vec3 p1, Vec3 p2, Vec3 p3) {
            // Vector look: faint fill, soft wide glow, then a thin bright line, in the ore's own colour.
            const auto lerp = [](Vec3 x, Vec3 y, float k) {
                return Vec3{x.x + (y.x - x.x) * k, x.y + (y.y - x.y) * k, x.z + (y.z - x.z) * k};
            };
            const auto both = [&](Vec3 q0, Vec3 q1, Vec3 q2, Vec3 q3, std::uint32_t alpha) {
                const std::uint32_t c = (color & 0x00FFFFFF) | (alpha << 24);
                addQuad(q0, q1, q2, q3, c);
                addQuad(q3, q2, q1, q0, c);
            };
            const auto border = [&](float t, std::uint32_t alpha) {
                const Vec3 i0 = lerp(p0, p2, t), i1 = lerp(p1, p3, t), i2 = lerp(p2, p0, t), i3 = lerp(p3, p1, t);
                both(p0, p1, i1, i0, alpha);
                both(p1, p2, i2, i1, alpha);
                both(p2, p3, i3, i2, alpha);
                both(p3, p0, i0, i3, alpha);
            };
            if (masking) { both(p0, p1, p2, p3, 0xFF); return; }
            both(p0, p1, p2, p3, 0x20);
            border(0.12f, 0x50);
            border(0.035f, 0xFF);
        };
        face(a, d, c, b);  // bottom (-Y)
        face(e, f, g, h);  // top (+Y)
        face(a, b, f, e);  // north (-Z)
        face(d, h, g, c);  // south (+Z)
        face(a, e, h, d);  // west (-X)
        face(b, c, g, f);  // east (+X)
    };

    for (const auto& box : g_boxes) {
        const Vec3 min{static_cast<float>(box.pos.x), static_cast<float>(box.pos.y), static_cast<float>(box.pos.z)};
        const Vec3 max{min.x + 1.0f, min.y + 1.0f, min.z + 1.0f};
        addBoxFilled(min, max, box.color);
    }

    drawQuads();
}

}  // namespace

OreOutlineModule::OreOutlineModule()
    : Module("Ore Glow", "Fills nearby ore and ancient debris with a glowing, see-in-the-dark colour (pairs well with EagleEye).") {
    showInMenu = true;
    g_mod = this;
}

OreOutlineModule::~OreOutlineModule() {
    if (g_mod == this) g_mod = nullptr;
}

void OreOutlineModule::onInit() {
    const auto tb = bedrocktools::memory::resolve(bedrocktools::memory::SignatureId::TessellatorBegin);
    if (tb) s_tessBegin = (Tessellator_begin_t)tb;

    const auto tc = bedrocktools::memory::resolve(bedrocktools::memory::SignatureId::TessellatorColor);
    if (tc) s_tessColor = (Tessellator_color_t)tc;

    const auto tv = bedrocktools::memory::resolve(bedrocktools::memory::SignatureId::TessellatorVertex);
    if (tv) s_tessVertex = (Tessellator_vertex_t)tv;

    const auto rm = bedrocktools::memory::resolve(bedrocktools::memory::SignatureId::MeshHelpersRenderMeshImmediately2);
    if (rm) s_renderMesh = (MeshHelpers_renderMeshImmediately_t)rm;

    bedrocktools::events::bus().subscribe<bedrocktools::events::LocalPlayerTickEvent>(
        [](auto& event) { tickCallback(event.player); });
}

void OreOutlineModule::onEnable() {
    g_ticksSinceScan = 1000;  // scan again right away instead of waiting out the old cadence
    bedrocktools::core::worldrender::subscribe(bedrocktools::core::worldrender::Phase::After, renderWorldOverlay);
}

void OreOutlineModule::onDisable() {
    g_boxes.clear();
}

void OreOutlineModule::loadConfig(const nlohmann::json& j) {
    Module::loadConfig(j);
    reachBlocks = j.value("reachBlocks", reachBlocks);
    rescanTicks = j.value("rescanTicks", rescanTicks);
}

void OreOutlineModule::saveConfig(nlohmann::json& j) {
    Module::saveConfig(j);
    j["reachBlocks"] = reachBlocks;
    j["rescanTicks"] = rescanTicks;
}
