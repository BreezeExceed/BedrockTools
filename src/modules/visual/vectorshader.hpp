#pragma once

#include "../Module.hpp"
#include <atomic>
#include <memory>

// Ore Glow draws between these two calls into a mask; the shader then runs only inside it.
bool vectorMaskBegin();
void vectorMaskEnd();

class VectorShaderModule : public Module {
public:
    VectorShaderModule();
    ~VectorShaderModule() override;
    void onInit() override;
    void onEnable() override;
    void onDisable() override;
    void onFrame() override;
    void onMenuRegistered() override;
    void loadConfig(const nlohmann::json& j) override;
    void saveConfig(nlohmann::json& j) override;
    void beforeClear(unsigned int mask);
    bool maskBegin();
    void maskEnd();

private:
    struct State;
    std::unique_ptr<State> m_state;
    std::atomic_bool m_active{false};
    std::atomic<float> m_edgeStrength{6.0f};     // how bold the traced lines are
    std::atomic<float> m_glowR{0.15f};
    std::atomic<float> m_glowG{1.0f};
    std::atomic<float> m_glowB{0.35f};
    std::atomic<float> m_scanlineStrength{0.25f};  // 0 = off, 1 = heavy CRT scan bands
    std::atomic<float> m_backgroundMix{0.35f};     // 0 = pure black behind the lines, 1 = full original scene
};
