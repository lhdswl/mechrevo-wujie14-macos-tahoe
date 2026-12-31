/*
 * NinpiaBacklight.cpp — Clean-room IODisplayParameterHandler for WUJIE 14 eDP PWM & MPCC OGAM.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 ninpia Contributors
 */
#include "NinpiaBacklight.hpp"
#include "NinpiaFramebuffer.hpp"

#include <IOKit/IOLib.h>

#define super IODisplayParameterHandler
OSDefineMetaClassAndStructors(NinpiaBacklight, IODisplayParameterHandler);

namespace {
static constexpr uint32_t kNinpiaBlMax = 1024u;
}

bool NinpiaBacklight::init(OSDictionary *dict) {
    if (!super::init(dict))
        return false;
    fProbeBrightSym = OSSymbol::withCStringNoCopy(kIODisplayBrightnessProbeKey);
    fProbeLinearSym = OSSymbol::withCStringNoCopy(kIODisplayLinearBrightnessProbeKey);
    fRgscSym        = OSSymbol::withCStringNoCopy("rgsc");
    fGgscSym        = OSSymbol::withCStringNoCopy("ggsc");
    fBgscSym        = OSSymbol::withCStringNoCopy("bgsc");
    fFlushSym       = OSSymbol::withCStringNoCopy("flush");
    fCommitSym      = OSSymbol::withCStringNoCopy("commit");
    return true;
}

void NinpiaBacklight::free() {
    OSSafeReleaseNULL(fProbeBrightSym);
    OSSafeReleaseNULL(fProbeLinearSym);
    OSSafeReleaseNULL(fRgscSym);
    OSSafeReleaseNULL(fGgscSym);
    OSSafeReleaseNULL(fBgscSym);
    OSSafeReleaseNULL(fFlushSym);
    OSSafeReleaseNULL(fCommitSym);
    super::free();
}

bool NinpiaBacklight::start(IOService *provider) {
    if (!super::start(provider))
        return false;
    fFb = OSDynamicCast(NinpiaAMDFramebuffer, provider);
    if (!fFb)
        return false;
    fLevel = fFb->readHardwareBrightness();
    setProperty("NinpiaBlLevel", fLevel, 32);
    return true;
}

void NinpiaBacklight::stop(IOService *provider) {
    fDisplay = nullptr;
    fFb = nullptr;
    super::stop(provider);
}

void NinpiaBacklight::syncTopParam(OSDictionary *fallback, const OSSymbol *key, SInt32 value) {
    if (!key)
        return;
    /* IODisplay::setProperties passes a per-key sub-dictionary as `params`, whereas
     * IODisplay::setParameter expects the top-level gIODisplayParametersKey dictionary.
     * Update both when distinct so callers reading either dictionary observe fresh values. */
    OSDictionary *topDict = nullptr;
    if (fDisplay) {
        OSObject *prop = fDisplay->copyProperty(gIODisplayParametersKey);
        if (OSDictionary *top = OSDynamicCast(OSDictionary, prop)) {
            IODisplay::setParameter(top, key, value);
            topDict = top;
        }
        OSSafeReleaseNULL(prop);
    }
    if (fallback && fallback != topDict)
        IODisplay::setParameter(fallback, key, value);
}

bool NinpiaBacklight::setDisplay(IODisplay *display) {
    fDisplay = display;
    if (!display)
        return true;
    if (!fFb)
        return false;

    OSObject *curProp = display->copyProperty(gIODisplayParametersKey);
    OSDictionary *cur = OSDynamicCast(OSDictionary, curProp);
    OSDictionary *params = cur ? OSDictionary::withDictionary(cur) : OSDictionary::withCapacity(10);
    OSSafeReleaseNULL(curProp);
    if (!params)
        return false;

    fLevel = fFb->readHardwareBrightness();
    const SInt32 br = static_cast<SInt32>(fLevel);

    /* CoreDisplay / CoreBrightness native built-in panel keys:
     * brightness + linear-brightness + usable-linear-brightness + probe keys + dsyp power state */
    const OSSymbol *brKeys[] = {
        gIODisplayBrightnessKey,
        gIODisplayLinearBrightnessKey,
        gIODisplayUsableLinearBrightnessKey,
        fProbeBrightSym,
        fProbeLinearSym,
    };
    for (const OSSymbol *k : brKeys) {
        if (k) {
            IODisplay::addParameter(params, k, 0, kNinpiaBlMax);
            IODisplay::setParameter(params, k, br);
        }
    }

    IODisplay::addParameter(params, gIODisplayPowerStateKey, 0, kIODisplayPowerStateOn);
    IODisplay::setParameter(params, gIODisplayPowerStateKey, kIODisplayPowerStateOn);

    const OSSymbol *gammaKeys[] = { fRgscSym, fGgscSym, fBgscSym };
    for (const OSSymbol *k : gammaKeys) {
        if (k) {
            IODisplay::addParameter(params, k, 0, 65536);
            IODisplay::setParameter(params, k, 65536);
        }
    }

    display->setProperty(gIODisplayParametersKey, params);
    params->release();
    setProperty("NinpiaBlLevel", fLevel, 32);
    IOLog("NinpiaDisplay: backlight bound to %s (level=%u/%u)\n",
          display->getName(), fLevel, kNinpiaBlMax);
    return true;
}

bool NinpiaBacklight::doIntegerSet(OSDictionary *params, const OSSymbol *paramName, UInt32 value) {
    if (!fFb || !paramName)
        return false;

    /* Probe keys perform pure 1:1 linear <-> perceptual slider mapping in IODisplayParameters
     * without disturbing live hardware PWM duty. */
    if ((fProbeBrightSym && paramName == fProbeBrightSym) ||
        (fProbeLinearSym && paramName == fProbeLinearSym)) {
        const SInt32 clamped = static_cast<SInt32>((value > kNinpiaBlMax) ? kNinpiaBlMax : value);
        syncTopParam(params, fProbeBrightSym, clamped);
        syncTopParam(params, fProbeLinearSym, clamped);
        return true;
    }

    if (fCommitSym && paramName == fCommitSym)
        return true;

    setProperty("NinpiaBlSets", ++fSets, 32);

    if (paramName == gIODisplayPowerStateKey) {
        fFb->setDarkPower(value == kIODisplayPowerStateOff);
        syncTopParam(params, gIODisplayPowerStateKey, static_cast<SInt32>(value));
        return true;
    }

    if ((fRgscSym && paramName == fRgscSym) ||
        (fGgscSym && paramName == fGgscSym) ||
        (fBgscSym && paramName == fBgscSym)) {
        const uint32_t clamped = (value > 65536u) ? 65536u : value;
        bool changed = false;
        if (paramName == fRgscSym && fScaleR != clamped)      { fScaleR = clamped; changed = true; }
        else if (paramName == fGgscSym && fScaleG != clamped) { fScaleG = clamped; changed = true; }
        else if (paramName == fBgscSym && fScaleB != clamped) { fScaleB = clamped; changed = true; }
        syncTopParam(params, paramName, static_cast<SInt32>(clamped));
        if (changed)
            fScaleDirty = true;
        /* Batch rgsc -> ggsc -> bgsc into ONE MPCC OGAM LUT upload instead of 3 back-to-back uploads.
         * Apply immediately once bgsc arrives (covers callers that skip explicit flush) and keep flush as fallback. */
        if (fScaleDirty && fBgscSym && paramName == fBgscSym) {
            fScaleDirty = false;
            fFb->applyGammaScales(fScaleR, fScaleG, fScaleB);
        }
        return true;
    }
    if (fFlushSym && paramName == fFlushSym) {
        if (fScaleDirty) {
            fScaleDirty = false;
            fFb->applyGammaScales(fScaleR, fScaleG, fScaleB);
        }
        return true;
    }

    if (paramName != gIODisplayBrightnessKey &&
        paramName != gIODisplayLinearBrightnessKey &&
        paramName != gIODisplayUsableLinearBrightnessKey) {
        return false;
    }

    const uint32_t clamped = (value > kNinpiaBlMax) ? kNinpiaBlMax : value;
    const bool isExplicit = (paramName == gIODisplayBrightnessKey);
    /* Never put framebuffer into fDarkPower on brightness=0 (that blanks VRAM and is reserved
     * for display sleep via dsyp/kConnectionPower); writeHardwareBrightnessRaw(0) cuts BLON=0 cleanly. */
    fLevel = fFb->setHardwareBrightness(clamped, isExplicit);

    const SInt32 levelVal = static_cast<SInt32>(fLevel);
    syncTopParam(params, gIODisplayBrightnessKey, levelVal);
    syncTopParam(params, gIODisplayLinearBrightnessKey, levelVal);
    syncTopParam(params, gIODisplayUsableLinearBrightnessKey, levelVal);
    setProperty("NinpiaBlLevel", fLevel, 32);
    return true;
}

bool NinpiaBacklight::doDataSet(const OSSymbol *, OSData *) {
    return false;
}

bool NinpiaBacklight::doUpdate() {
    if (!fFb)
        return false;
    fLevel = fFb->readHardwareBrightness();
    const SInt32 levelVal = static_cast<SInt32>(fLevel);
    syncTopParam(nullptr, gIODisplayBrightnessKey, levelVal);
    syncTopParam(nullptr, gIODisplayLinearBrightnessKey, levelVal);
    syncTopParam(nullptr, gIODisplayUsableLinearBrightnessKey, levelVal);
    return true;
}
