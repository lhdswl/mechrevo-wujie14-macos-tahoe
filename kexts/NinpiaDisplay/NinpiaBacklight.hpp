/*
 * NinpiaBacklight.hpp — Clean-room IODisplayParameterHandler for eDP PWM backlight & Gamma scale.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 ninpia Contributors
 */
#ifndef NINPIA_BACKLIGHT_HPP
#define NINPIA_BACKLIGHT_HPP

#include <IOKit/graphics/IODisplay.h>

class NinpiaAMDFramebuffer;

class NinpiaBacklight : public IODisplayParameterHandler {
    OSDeclareDefaultStructors(NinpiaBacklight);

public:
    bool init(OSDictionary *dict = nullptr) override;
    void free() override;
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;

    bool setDisplay(IODisplay *display) override;
    bool doIntegerSet(OSDictionary *params, const OSSymbol *paramName, UInt32 value) override;
    bool doDataSet(const OSSymbol *paramName, OSData *value) override;
    bool doUpdate() override;

private:
    void syncTopParam(OSDictionary *fallback, const OSSymbol *key, SInt32 value);

    NinpiaAMDFramebuffer *fFb{nullptr};
    IODisplay         *fDisplay{nullptr};
    const OSSymbol    *fProbeBrightSym{nullptr};
    const OSSymbol    *fProbeLinearSym{nullptr};
    const OSSymbol    *fRgscSym{nullptr};
    const OSSymbol    *fGgscSym{nullptr};
    const OSSymbol    *fBgscSym{nullptr};
    const OSSymbol    *fFlushSym{nullptr};
    const OSSymbol    *fCommitSym{nullptr};
    uint32_t           fLevel{1024u};
    uint32_t           fSets{0u};
    uint32_t           fScaleR{65536u};
    uint32_t           fScaleG{65536u};
    uint32_t           fScaleB{65536u};
    bool               fScaleDirty{false};
};

#endif /* NINPIA_BACKLIGHT_HPP */
