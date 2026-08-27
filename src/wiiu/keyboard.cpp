#include "keyboard.h"

#include <nn/swkbd/swkbd_cpp.h>

#include <coreinit/filesystem.h>
#include <coreinit/memdefaultheap.h>
#include <vpad/input.h>

#include <cstring>

namespace {

FSClient* sFsClient = nullptr;
void* sWorkMemory = nullptr;
bool sKeyboardOpen = false;

// swkbd works in UTF-16; everything we care about here (IPs/hostnames) is
// plain ASCII, so these conversions are intentionally simple.
constexpr int kBufChars = 256;
char16_t sInitialTextBuf[kBufChars];
char16_t sHintTextBuf[kBufChars];
char sUtf8Buf[kBufChars];

void Utf8ToUtf16(const char* src, char16_t* dst, int maxLen) {
    int i = 0;
    if (src) {
        for (; src[i] != '\0' && i < maxLen - 1; i++) {
            dst[i] = (unsigned char) src[i];
        }
    }
    dst[i] = 0;
}

void Utf16ToUtf8(const char16_t* src, char* dst, int maxLen) {
    int i = 0;
    if (src) {
        for (; src[i] != 0 && i < maxLen - 1; i++) {
            dst[i] = (src[i] < 128) ? (char) src[i] : '?';
        }
    }
    dst[i] = '\0';
}

void CleanupPartial() {
    if (sWorkMemory) {
        MEMFreeToDefaultHeap(sWorkMemory);
        sWorkMemory = nullptr;
    }
    if (sFsClient) {
        FSDelClient(sFsClient, FS_ERROR_FLAG_ALL);
        MEMFreeToDefaultHeap(sFsClient);
        sFsClient = nullptr;
    }
}

} // namespace

extern "C" {

bool Keyboard_Open(const char* initial_text, const char* hint_text, int max_length) {
    if (sKeyboardOpen) {
        return true;
    }

    sFsClient = (FSClient*) MEMAllocFromDefaultHeap(sizeof(FSClient));
    if (!sFsClient) {
        return false;
    }
    std::memset(sFsClient, 0, sizeof(FSClient));

    FSInit();
    FSAddClient(sFsClient, FS_ERROR_FLAG_ALL);

    uint32_t workMemSize = nn::swkbd::GetWorkMemorySize(0);
    sWorkMemory = MEMAllocFromDefaultHeap(workMemSize);
    if (!sWorkMemory) {
        CleanupPartial();
        return false;
    }

    nn::swkbd::CreateArg createArg;
    createArg.workMemory = sWorkMemory;
    createArg.regionType = nn::swkbd::RegionType::USA;
    createArg.fsClient = sFsClient;

    if (!nn::swkbd::Create(createArg)) {
        CleanupPartial();
        return false;
    }

    Utf8ToUtf16(initial_text, sInitialTextBuf, kBufChars);
    Utf8ToUtf16(hint_text, sHintTextBuf, kBufChars);
    sUtf8Buf[0] = '\0';

    nn::swkbd::AppearArg appearArg;
    appearArg.keyboardArg.configArg.keyboardMode = nn::swkbd::KeyboardMode::Utf8;
    appearArg.keyboardArg.configArg.showWordSuggestions = false;
    appearArg.inputFormArg.initialText = sInitialTextBuf;
    appearArg.inputFormArg.hintText = sHintTextBuf;
    appearArg.inputFormArg.maxTextLength =
        (max_length > 0 && max_length < kBufChars) ? max_length : (kBufChars - 1);

    if (!nn::swkbd::AppearInputForm(appearArg)) {
        nn::swkbd::Destroy();
        CleanupPartial();
        return false;
    }

    sKeyboardOpen = true;
    return true;
}

void Keyboard_Update(void) {
    if (!sKeyboardOpen) {
        return;
    }

    VPADStatus vpad;
    VPADReadError err;
    VPADRead(VPAD_CHAN_0, &vpad, 1, &err);

    if (err == VPAD_READ_SUCCESS) {
        // Raw touch panel data from VPADRead() is uncalibrated -- it has
        // to be run through VPADGetTPCalibratedPoint() before it means
        // anything in screen coordinates (the app's own touch handling
        // in input.c already does this; this was missing here, and is
        // what made touches only register correctly via D-Pad/A, never
        // via an actual finger).
        VPADTouchData calibrated;
        VPADGetTPCalibratedPoint(VPAD_CHAN_0, &calibrated, &vpad.tpNormal);
        vpad.tpNormal = calibrated;
    }

    nn::swkbd::ControllerInfo controllerInfo;
    controllerInfo.vpad = (err == VPAD_READ_SUCCESS) ? &vpad : nullptr;
    for (auto& kpad : controllerInfo.kpad) {
        kpad = nullptr;
    }

    if (nn::swkbd::IsNeedCalcSubThreadFont()) {
        nn::swkbd::CalcSubThreadFont();
    }
    if (nn::swkbd::IsNeedCalcSubThreadPredict()) {
        nn::swkbd::CalcSubThreadPredict();
    }

    nn::swkbd::Calc(controllerInfo);

    Utf16ToUtf8(nn::swkbd::GetInputFormString(), sUtf8Buf, kBufChars);
}

void Keyboard_DrawTV(void) {
    if (sKeyboardOpen) {
        nn::swkbd::DrawTV();
    }
}

void Keyboard_DrawDRC(void) {
    if (sKeyboardOpen) {
        nn::swkbd::DrawDRC();
    }
}

bool Keyboard_IsDone(void) {
    if (!sKeyboardOpen) {
        return false;
    }
    bool selected = false;
    return nn::swkbd::IsDecideOkButton(&selected);
}

bool Keyboard_WasCancelled(void) {
    if (!sKeyboardOpen) {
        return false;
    }
    bool selected = false;
    return nn::swkbd::IsDecideCancelButton(&selected);
}

const char* Keyboard_GetText(void) {
    return sUtf8Buf;
}

void Keyboard_Close(void) {
    if (!sKeyboardOpen) {
        return;
    }

    nn::swkbd::DisappearInputForm();
    nn::swkbd::Destroy();
    CleanupPartial();

    sKeyboardOpen = false;
}

} // extern "C"
