#pragma once

#include "../Module.hpp"

class OreOutlineModule : public Module {
public:
    OreOutlineModule();
    ~OreOutlineModule() override;

    void onInit() override;
    void onEnable() override;
    void onDisable() override;
    void loadConfig(const nlohmann::json& j) override;
    void saveConfig(nlohmann::json& j) override;

    int reachBlocks = 24;  // how far out (in blocks) to look for ore/ancient debris
    int rescanTicks = 4;   // re-scan the area every N game ticks (lower = fresher, more cost)
};
