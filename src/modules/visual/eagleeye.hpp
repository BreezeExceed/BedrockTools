#pragma once

#include "../Module.hpp"
#include <atomic>

class EagleEyeModule final : public Module {
public:
    EagleEyeModule();
    ~EagleEyeModule() override;

    void onInit() override;
    void onEnable() override;
    void onDisable() override;
    void onFrame() override;
    void onMenuRegistered() override;
    void loadConfig(const nlohmann::json& j) override;
    void saveConfig(nlohmann::json& j) override;

    bool oreHighlight = true;     // outline ores with coloured boxes
    int oreRange = 48;            // blocks
    float oreThickness = 3.0f;    // line thickness of the boxes

private:
    bool m_hooked = false;
    bool m_buttonRegistered = false;
    std::atomic_bool m_buttonActive{false};
    std::atomic_bool m_buttonUsed{false};  // the button has reported a state at least once
    std::atomic_bool m_stateDirty{false};
    void installHooks();
    void updateButton();
    bool wantActive() const;
    void syncActive();
};
