#pragma once

#include <jni.h>

namespace bedrocktools::launcher {

void initializeOverlayBridge(JavaVM* vm);
void setFreelookOverlayVisible(bool visible);
void setFreelookOverlayOpacity(float opacity);
void resetFreelookOverlay();
void setEagleEyeOverlayVisible(bool visible);
void resetEagleEyeOverlay();
void pollOverlayBridge();

}
