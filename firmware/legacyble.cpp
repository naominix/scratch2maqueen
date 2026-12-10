#include "pxt.h"

// MakeCode core's native WS2812 sender (libs/core/light.cpp) is
// linked into every micro:bit build, for both V1 (DAL) and V2
// (CODAL). The bottom lamps sit on P15 (DigitalPin.P15 == 115).
namespace light {
void sendWS2812Buffer(pxt::Buffer buf, int pin);
}
constexpr int glowPin = 115;

// Convert a hue (0-359) at full saturation and value to RGB
// bytes. Used by the firmware-side rainbow animation, which
// replaced the extension-side one: Scratch now sends a single
// start command and the hue wheel turns in publish(), so a
// running animation costs no BLE write traffic at all. (A
// sustained stream of animation writes from the extension,
// combined with other commands, hung V1's BLE stack within
// minutes; the static command load does not.)
inline void hueToRgb(int hue, uint8_t *rgb) {
    const int sector = hue / 60;              // 0..5
    const int frac = (hue % 60) * 255 / 60;   // 0..255 ramp
    uint8_t r = 0, g = 0, b = 0;
    switch (sector) {
        case 0: r = 255; g = (uint8_t)frac; b = 0; break;
        case 1: r = (uint8_t)(255 - frac); g = 255; b = 0; break;
        case 2: r = 0; g = 255; b = (uint8_t)frac; break;
        case 3: r = 0; g = (uint8_t)(255 - frac); b = 255; break;
        case 4: r = (uint8_t)frac; g = 0; b = 255; break;
        default: r = 255; g = 0; b = (uint8_t)(255 - frac); break;
    }
    rgb[0] = r;
    rgb[1] = g;
    rgb[2] = b;
}

#if MICROBIT_CODAL && CONFIG_ENABLED(DEVICE_BLE)
#include "MicroBitBLEManager.h"
#include "MicroBitBLEService.h"

using namespace codal;

namespace {

// The primary service uses a 16-bit UUID and the two characteristics share a vendor base.
constexpr uint16_t serviceUuid = 0xf005;
constexpr uint8_t characteristicBase[] = {
    0x52, 0x61, 0x00, 0x00, 0xfa, 0x7e, 0x42, 0xab,
    0x85, 0x0b, 0x7c, 0x80, 0x22, 0x00, 0x97, 0xcc
};


// Drive the WS2812 strip straight through the PWM peripheral in
// one-shot mode. The stock CODAL driver (light::sendWS2812Buffer)
// streams samples through its DataStream framework: buffers are
// heap-allocated from the PWM interrupt handler and the calling
// fiber blocks on a lock until playback finishes. Under a
// sustained animation alongside BLE traffic that machinery made
// the SoftDevice fault (panic 070) after a few tens of seconds,
// so the firmware clocks the frame out itself: no heap, no
// interrupts of its own, no streaming state. PWM2 is otherwise
// unused by this firmware (the micro:bit speaker is never
// driven from it).
void sendGlowFrame(const uint8_t *wire) {
    static uint16_t seq[96 + 50];
    static bool configured = false;
    for (int i = 0; i < 12; ++i) {
        for (int bit = 0; bit < 8; ++bit) {
            // Same duty values as CODAL's WS2812B driver at an
            // 800 kHz sample rate: 12/20 ticks high for a 1 bit,
            // 5/20 for a 0 bit; the top bit is a polarity flag.
            seq[i * 8 + bit] = (wire[i] & (0x80 >> bit)) ? (0x8000 | 12) : (0x8000 | 5);
        }
    }
    for (int i = 96; i < 96 + 50; ++i) {
        seq[i] = 0x8000; // low padding; doubles as the reset latch
    }
    if (!configured) {
        auto *pin = pxt::getPin(glowPin);
        const uint32_t name = pin ? (uint32_t)pin->name : 15;
        NRF_PWM2->ENABLE = 0;
        NRF_PWM2->PSEL.OUT[0] = name >= 32 ? (0x20u | (name - 32)) : name;
        NRF_PWM2->PSEL.OUT[1] = 0xffffffffu;
        NRF_PWM2->PSEL.OUT[2] = 0xffffffffu;
        NRF_PWM2->PSEL.OUT[3] = 0xffffffffu;
        NRF_PWM2->MODE = 0;        // up counter
        NRF_PWM2->PRESCALER = 0;   // 16 MHz
        NRF_PWM2->COUNTERTOP = 20; // 1.25 us per sample
        NRF_PWM2->DECODER = 0;     // common load, counted refresh
        NRF_PWM2->LOOP = 0;
        NRF_PWM2->SHORTS = 0;
        NRF_PWM2->ENABLE = 1;
        configured = true;
    }
    NRF_PWM2->SEQ[0].PTR = (uint32_t)seq;
    NRF_PWM2->SEQ[0].CNT = 96 + 50;
    NRF_PWM2->SEQ[0].REFRESH = 0;
    NRF_PWM2->SEQ[0].ENDDELAY = 0;
    NRF_PWM2->EVENTS_SEQEND[0] = 0;
    NRF_PWM2->EVENTS_STOPPED = 0;
    NRF_PWM2->TASKS_SEQSTART[0] = 1;
    // Playback takes about 180 us. Wait for it with interrupts
    // left enabled, so the DMA never reads a stale buffer and
    // the SoftDevice is never blocked by this code.
    for (int waited = 0; waited < 200000 && NRF_PWM2->EVENTS_SEQEND[0] == 0; ++waited) {
    }
    NRF_PWM2->TASKS_STOP = 1;
}

class ScratchMaqueenService : public MicroBitBLEService {
    enum { Notify, Write, CharacteristicCount };
    static constexpr int packetSize = 20;
    MicroBitBLEChar characteristics[CharacteristicCount] = {};
    uint8_t notifyValue[packetSize] = {};
    uint8_t writeValue[packetSize] = {};
    int16_t slots[4] = {};
    uint8_t pendingDisplay[packetSize] = {};
    int pendingLength = 0;
    uint8_t lastDisplay[packetSize] = {};
    int lastDisplayLength = 0;
    uint32_t lastGlowMs = 0;
    uint8_t pendingGlow[12] = {};
    int pendingGlowLength = 0;
    bool rainbowActive = false;
    int rainbowHue = 0;
    int toneFreq = 0;
    int toneMs = 0;
    bool tonePending = false;

    void resetCommands() {
        memset(slots, 0, sizeof(slots));
        pendingLength = 0;
        pendingGlowLength = 0;
        rainbowActive = false;
        tonePending = false;
    }

public:
    ScratchMaqueenService() {
        bs_uuid_type = BLE_UUID_TYPE_BLE;
        CreateService(serviceUuid);
        RegisterBaseUUID(characteristicBase);
        CreateCharacteristic(Notify, 0xda01, notifyValue,
                             packetSize, packetSize, microbit_propREAD | microbit_propNOTIFY);
        CreateCharacteristic(Write, 0xda02, writeValue, 0, packetSize,
                             microbit_propWRITE | microbit_propWRITE_WITHOUT);
    }

    int characteristicCount() override { return CharacteristicCount; }
    MicroBitBLEChar *characteristicPtr(int index) override { return &characteristics[index]; }

    void onConnect(const microbit_ble_evt_t *) override { resetCommands(); }
    void onDisconnect(const microbit_ble_evt_t *) override { resetCommands(); }

    void onDataWritten(const microbit_ble_evt_write_t *event) override {
        if (event->handle != valueHandle(Write) || event->offset != 0 ||
            event->len == 0 || event->len > packetSize) {
            return;
        }
        const uint8_t *data = event->data;
        if (data[0] == 0xa0 && event->len == 4) {
            const unsigned slot = data[1];
            const int word = data[2] | (data[3] << 8);
            const int value = word >= 0x8000 ? word - 0x10000 : word;
            if (slot < 2) {
                slots[slot] = value;
            } else if (slot == 2) {
                // V5 headlight colors: low byte = left, high byte =
                // right, each a chassis color code (1-7 colors, 8 off,
                // 13-18 effects). Masked to 6 bits per side.
                slots[2] = value & 0x3f3f;
            } else if (slot == 3) {
                slots[3] = value & 0x0c;
            }
        } else if (data[0] == 0x83 && event->len == 13) {
            // Bottom WS2812 lamps: 4 lamps x RGB bytes, applied
            // by publish() in the MakeCode fiber. Setting colors
            // by hand stops a running rainbow.
            rainbowActive = false;
            memcpy(pendingGlow, data + 1, 12);
            pendingGlowLength = 12;
        } else if (data[0] == 0x84 && event->len == 2) {
            // Rainbow animation control: byte 1 != 0 starts the
            // animation (from red), 0 stops it. The animation
            // itself runs in publish(); see hueToRgb above.
            rainbowActive = data[1] != 0;
            if (rainbowActive) {
                rainbowHue = 0;
            }
        } else if (data[0] == 0x85 && event->len == 5) {
            // Buzzer tone on P0: bytes 1-2 hold the frequency in
            // Hz and bytes 3-4 the duration in ms, both
            // little-endian. A frequency of 0 stops the tone.
            // Only the request is recorded here; the MakeCode
            // fiber plays it (see takeTone and main.ts), so a
            // long tone never blocks this handler.
            toneFreq = data[1] | (data[2] << 8);
            toneMs = data[3] | (data[4] << 8);
            tonePending = true;
        } else if (data[0] == 0x81 || (data[0] == 0x82 && event->len == 6)) {
            memcpy(pendingDisplay, data, event->len);
            pendingLength = event->len;
        }
    }

    int command(int slot) {
        return slot >= 0 && slot < 4 && getConnected() ? slots[slot] : 0;
    }

    int takeTone() {
        // Returns the pending buzzer request packed as
        // (duration ms << 16) | frequency Hz, or -1 when no
        // request is waiting. Each request is handed out once.
        if (!tonePending) {
            return -1;
        }
        tonePending = false;
        return (toneMs << 16) | toneFreq;
    }

    void publish(pxt::Buffer frame) {
        if (!getConnected() || frame->length != packetSize) {
            return;
        }
        notifyChrValue(Notify, frame->data, packetSize);

        // Apply pending bottom-lamp colors in this fiber too,
        // throttled to at most one send every 200 ms.
        // Sending every animation frame at the full command
        // rate (e.g. a rainbow at 10 Hz) loads the BLE stack
        // for no visual gain, so frames are coalesced to at
        // most one send every 200 ms. Newer colors overwrite
        // the pending frame, so the strip always shows the
        // freshest one.
        if (pendingGlowLength == 12) {
            const uint32_t nowMs = (uint32_t)pxt::uBit.systemTime();
            if (nowMs - lastGlowMs >= 200) {
                uint8_t rgb[12];
                memcpy(rgb, pendingGlow, 12);
                pendingGlowLength = 0;
                lastGlowMs = nowMs;
                uint8_t wire[12];
                for (int i = 0; i < 4; ++i) {
                    // The Scratch side sends red, green, blue per lamp;
                    // the WS2812 wire order is green, red, blue.
                    wire[3 * i] = rgb[3 * i + 1];
                    wire[3 * i + 1] = rgb[3 * i];
                    wire[3 * i + 2] = rgb[3 * i + 2];
                }
                sendGlowFrame(wire);
            }
        }

        // Firmware-side rainbow animation: while it runs, the
        // hue wheel turns here at the same 200 ms cadence (12
        // degrees per step, lamps offset by 30 degrees, as the
        // old extension-side animation did). A manual color
        // frame (pendingGlow) takes precedence and stops the
        // rainbow in the write handler.
        if (rainbowActive && pendingGlowLength == 0) {
            const uint32_t nowMs = (uint32_t)pxt::uBit.systemTime();
            if (nowMs - lastGlowMs >= 200) {
                lastGlowMs = nowMs;
                uint8_t wire[12];
                for (int i = 0; i < 4; ++i) {
                    uint8_t rgb[3];
                    hueToRgb((rainbowHue + 30 * i) % 360, rgb);
                    wire[3 * i] = rgb[1];
                    wire[3 * i + 1] = rgb[0];
                    wire[3 * i + 2] = rgb[2];
                }
                rainbowHue = (rainbowHue + 12) % 360;
                sendGlowFrame(wire);
            }
        }

        // Run display work in the MakeCode fiber instead of the BLE callback.
        const int len = pendingLength;
        if (len == 0) {
            return;
        }
        uint8_t command[packetSize];
        memcpy(command, pendingDisplay, len);
        pendingLength = 0;
        if (len == lastDisplayLength && memcmp(command, lastDisplay, len) == 0) {
            // The same image or text is already on the display.
            // Re-applying it would only stop and restart the
            // display animation work again and again when a
            // program resends a static image in a loop.
            return;
        }
        memcpy(lastDisplay, command, len);
        lastDisplayLength = len;
        auto &display = pxt::uBit.display;
        display.stopAnimation();
        if (command[0] == 0x81) {
            char text[packetSize];
            memcpy(text, command + 1, len - 1);
            text[len - 1] = '\0';
            display.scrollAsync(ManagedString(text), 120);
        } else {
            for (int y = 0; y < 5; ++y) {
                for (int x = 0; x < 5; ++x) {
                    display.image.setPixelValue(x, y, (command[y + 1] & (1 << x)) ? 255 : 0);
                }
            }
        }
    }
};

ScratchMaqueenService *service = nullptr;

uint32_t advertiseLegacyUuid() {
    // CODAL has already allocated its first advertising set (handle 0).
    // Reconfigure that set so CODAL can restart it after a disconnect.
    auto *manager = MicroBitBLEManager::getInstance();
    manager->stopAdvertising();

    static uint8_t payload[BLE_GAP_ADV_SET_DATA_SIZE_MAX] = {
        2, BLE_GAP_AD_TYPE_FLAGS, BLE_GAP_ADV_FLAGS_LE_ONLY_GENERAL_DISC_MODE,
        3, BLE_GAP_AD_TYPE_16BIT_SERVICE_UUID_MORE_AVAILABLE, 0x05, 0xf0
    };
    uint16_t nameLength = sizeof(payload) - 9;
    const uint32_t nameStatus = sd_ble_gap_device_name_get(payload + 9, &nameLength);
    uint16_t payloadLength = 7;
    if (nameStatus == NRF_SUCCESS && nameLength <= sizeof(payload) - 9) {
        payload[7] = nameLength + 1;
        payload[8] = BLE_GAP_AD_TYPE_COMPLETE_LOCAL_NAME;
        payloadLength = 9 + nameLength;
    }

    ble_gap_adv_data_t data = {};
    data.adv_data.p_data = payload;
    data.adv_data.len = payloadLength;

    ble_gap_adv_params_t params = {};
    params.properties.type = BLE_GAP_ADV_TYPE_CONNECTABLE_SCANNABLE_UNDIRECTED;
    params.interval = 320; // 200 ms in SoftDevice units.
    params.filter_policy = BLE_GAP_ADV_FP_ANY;
    params.primary_phy = BLE_GAP_PHY_1MBPS;

    uint8_t handle = 0;
    const uint32_t status = sd_ble_gap_adv_set_configure(&handle, &data, &params);
    if (status != NRF_SUCCESS) {
        return status;
    }
    manager->setAdvertiseOnDisconnect(true);
    // CODAL initializes the micro:bit SoftDevice connection configuration with tag 1.
    return sd_ble_gap_adv_start(handle, 1);
}

} // namespace
#endif

#if !MICROBIT_CODAL
#include "MicroBit.h"

// DAL (micro:bit V1) implementation of the same service. The wire protocol
// is identical to the CODAL service above; the BLE plumbing follows the
// pattern proven by yokobond/pxt-scratch-more v0.3.2 (MIT) on V1 hardware.
namespace {

const uint16_t dalServiceUuid = 0xf005;
const uint8_t dalNotifyUuid[16] = {
    0x52, 0x61, 0xda, 0x01, 0xfa, 0x7e, 0x42, 0xab,
    0x85, 0x0b, 0x7c, 0x80, 0x22, 0x00, 0x97, 0xcc
};
const uint8_t dalWriteUuid[16] = {
    0x52, 0x61, 0xda, 0x02, 0xfa, 0x7e, 0x42, 0xab,
    0x85, 0x0b, 0x7c, 0x80, 0x22, 0x00, 0x97, 0xcc
};

class ScratchMaqueenServiceDal {
    static constexpr int packetSize = 20;
    uint8_t notifyValue[packetSize] = {};
    uint8_t writeValue[packetSize] = {};
    int16_t slots[4] = {};
    uint8_t pendingDisplay[packetSize] = {};
    int pendingLength = 0;
    uint8_t lastDisplay[packetSize] = {};
    int lastDisplayLength = 0;
    uint32_t lastGlowMs = 0;
    uint8_t pendingGlow[12] = {};
    int pendingGlowLength = 0;
    bool rainbowActive = false;
    int rainbowHue = 0;
    int toneFreq = 0;
    int toneMs = 0;
    bool tonePending = false;
    GattAttribute::Handle_t notifyHandle = 0;
    GattAttribute::Handle_t writeHandle = 0;

    void resetCommands() {
        memset(slots, 0, sizeof(slots));
        pendingLength = 0;
        pendingGlowLength = 0;
        rainbowActive = false;
        tonePending = false;
    }

    bool connected() {
        return uBit.ble && uBit.ble->gap().getState().connected;
    }

public:
    ScratchMaqueenServiceDal() {
        GattCharacteristic notifyChr(
            dalNotifyUuid, notifyValue, 0, packetSize,
            GattCharacteristic::BLE_GATT_CHAR_PROPERTIES_READ |
                GattCharacteristic::BLE_GATT_CHAR_PROPERTIES_NOTIFY);
        GattCharacteristic writeChr(
            dalWriteUuid, writeValue, 0, packetSize,
            GattCharacteristic::BLE_GATT_CHAR_PROPERTIES_WRITE |
                GattCharacteristic::BLE_GATT_CHAR_PROPERTIES_WRITE_WITHOUT_RESPONSE);
        notifyChr.requireSecurity(SecurityManager::MICROBIT_BLE_SECURITY_LEVEL);
        writeChr.requireSecurity(SecurityManager::MICROBIT_BLE_SECURITY_LEVEL);

        GattCharacteristic *characteristics[] = {&notifyChr, &writeChr};
        GattService service(dalServiceUuid, characteristics,
                            sizeof(characteristics) / sizeof(GattCharacteristic *));
        uBit.ble->addService(service);
        notifyHandle = notifyChr.getValueHandle();
        writeHandle = writeChr.getValueHandle();
        uBit.ble->gattServer().write(notifyHandle, notifyValue, packetSize);

        const uint16_t uuid16List[] = {dalServiceUuid};
        uBit.ble->gap().accumulateAdvertisingPayload(
            GapAdvertisingData::INCOMPLETE_LIST_16BIT_SERVICE_IDS,
            (uint8_t *)uuid16List, sizeof(uuid16List));

        uBit.ble->onDataWritten(this, &ScratchMaqueenServiceDal::onDataWritten);
        uBit.messageBus.listen(MICROBIT_ID_BLE, MICROBIT_BLE_EVT_CONNECTED, this,
                               &ScratchMaqueenServiceDal::onConnected,
                               MESSAGE_BUS_LISTENER_IMMEDIATE);
        uBit.messageBus.listen(MICROBIT_ID_BLE, MICROBIT_BLE_EVT_DISCONNECTED, this,
                               &ScratchMaqueenServiceDal::onDisconnected,
                               MESSAGE_BUS_LISTENER_IMMEDIATE);
    }

    void onConnected(MicroBitEvent) { resetCommands(); }
    void onDisconnected(MicroBitEvent) { resetCommands(); }

    void onDataWritten(const GattWriteCallbackParams *params) {
        if (params->handle != writeHandle || params->len == 0 ||
            params->len > packetSize) {
            return;
        }
        const uint8_t *data = params->data;
        if (data[0] == 0xa0 && params->len == 4) {
            const unsigned slot = data[1];
            const int word = data[2] | (data[3] << 8);
            const int value = word >= 0x8000 ? word - 0x10000 : word;
            if (slot < 2) {
                slots[slot] = value;
            } else if (slot == 2) {
                // V5 headlight colors: low byte = left, high byte =
                // right, each a chassis color code (1-7 colors, 8 off,
                // 13-18 effects). Masked to 6 bits per side.
                slots[2] = value & 0x3f3f;
            } else if (slot == 3) {
                slots[3] = value & 0x0c;
            }
        } else if (data[0] == 0x83 && params->len == 13) {
            // Bottom WS2812 lamps: 4 lamps x RGB bytes, applied
            // by publish() in the MakeCode fiber. Setting colors
            // by hand stops a running rainbow.
            rainbowActive = false;
            memcpy(pendingGlow, data + 1, 12);
            pendingGlowLength = 12;
        } else if (data[0] == 0x84 && params->len == 2) {
            // Rainbow animation control: byte 1 != 0 starts the
            // animation (from red), 0 stops it. The animation
            // itself runs in publish(); see hueToRgb above.
            rainbowActive = data[1] != 0;
            if (rainbowActive) {
                rainbowHue = 0;
            }
        } else if (data[0] == 0x85 && params->len == 5) {
            // Buzzer tone on P0: bytes 1-2 hold the frequency in
            // Hz and bytes 3-4 the duration in ms, both
            // little-endian. A frequency of 0 stops the tone.
            // Only the request is recorded here; the MakeCode
            // fiber plays it (see takeTone and main.ts), so a
            // long tone never blocks this handler.
            toneFreq = data[1] | (data[2] << 8);
            toneMs = data[3] | (data[4] << 8);
            tonePending = true;
        } else if (data[0] == 0x81 || (data[0] == 0x82 && params->len == 6)) {
            memcpy(pendingDisplay, data, params->len);
            pendingLength = params->len;
        }
    }

    int command(int slot) {
        return slot >= 0 && slot < 4 && connected() ? slots[slot] : 0;
    }

    int takeTone() {
        // Returns the pending buzzer request packed as
        // (duration ms << 16) | frequency Hz, or -1 when no
        // request is waiting. Each request is handed out once.
        if (!tonePending) {
            return -1;
        }
        tonePending = false;
        return (toneMs << 16) | toneFreq;
    }

    void publish(pxt::Buffer frame) {
        if (!connected() || frame->length != packetSize) {
            return;
        }
        uBit.ble->gattServer().notify(notifyHandle, frame->data, packetSize);

        // Apply pending bottom-lamp colors in this fiber too,
        // throttled to at most one send every 200 ms.
        // See the CODAL implementation above for why. Newer
        // colors overwrite the pending frame, so the strip
        // always shows the freshest one.
        if (pendingGlowLength == 12) {
            const uint32_t nowMs = (uint32_t)uBit.systemTime();
            if (nowMs - lastGlowMs >= 200) {
                uint8_t rgb[12];
                memcpy(rgb, pendingGlow, 12);
                pendingGlowLength = 0;
                lastGlowMs = nowMs;
                uint8_t wire[12];
                for (int i = 0; i < 4; ++i) {
                    // The Scratch side sends red, green, blue per lamp;
                    // the WS2812 wire order is green, red, blue.
                    wire[3 * i] = rgb[3 * i + 1];
                    wire[3 * i + 1] = rgb[3 * i];
                    wire[3 * i + 2] = rgb[3 * i + 2];
                }
                light::sendWS2812Buffer(pxt::mkBuffer(wire, 12), glowPin);
            }
        }

        // Firmware-side rainbow animation: while it runs, the
        // hue wheel turns here at the same 200 ms cadence (12
        // degrees per step, lamps offset by 30 degrees, as the
        // old extension-side animation did). A manual color
        // frame (pendingGlow) takes precedence and stops the
        // rainbow in the write handler.
        if (rainbowActive && pendingGlowLength == 0) {
            const uint32_t nowMs = (uint32_t)uBit.systemTime();
            if (nowMs - lastGlowMs >= 200) {
                lastGlowMs = nowMs;
                uint8_t wire[12];
                for (int i = 0; i < 4; ++i) {
                    uint8_t rgb[3];
                    hueToRgb((rainbowHue + 30 * i) % 360, rgb);
                    wire[3 * i] = rgb[1];
                    wire[3 * i + 1] = rgb[0];
                    wire[3 * i + 2] = rgb[2];
                }
                rainbowHue = (rainbowHue + 12) % 360;
                light::sendWS2812Buffer(pxt::mkBuffer(wire, 12), glowPin);
            }
        }

        // Run display work in the MakeCode fiber instead of the BLE callback.
        const int len = pendingLength;
        if (len == 0) {
            return;
        }
        uint8_t command[packetSize];
        memcpy(command, pendingDisplay, len);
        pendingLength = 0;
        if (len == lastDisplayLength && memcmp(command, lastDisplay, len) == 0) {
            // The same image or text is already on the display.
            // Re-applying it would only stop and restart the
            // display animation work again and again when a
            // program resends a static image in a loop.
            return;
        }
        memcpy(lastDisplay, command, len);
        lastDisplayLength = len;
        auto &display = uBit.display;
        display.stopAnimation();
        if (command[0] == 0x81) {
            char text[packetSize];
            memcpy(text, command + 1, len - 1);
            text[len - 1] = '\0';
            display.scrollAsync(ManagedString(text), 120);
        } else {
            for (int y = 0; y < 5; ++y) {
                for (int x = 0; x < 5; ++x) {
                    display.image.setPixelValue(x, y, (command[y + 1] & (1 << x)) ? 255 : 0);
                }
            }
        }
    }
};

ScratchMaqueenServiceDal *dalService = nullptr;

} // namespace
#endif

namespace LegacyBle {

//%
int start() {
#if MICROBIT_CODAL && CONFIG_ENABLED(DEVICE_BLE)
    if (!service) {
        service = new ScratchMaqueenService();
    }
    return advertiseLegacyUuid();
#elif !MICROBIT_CODAL
    if (!dalService) {
        dalService = new ScratchMaqueenServiceDal();
    }
    return 0;
#else
    return -1;
#endif
}

//%
int command(int slot) {
#if MICROBIT_CODAL && CONFIG_ENABLED(DEVICE_BLE)
    return service ? service->command(slot) : 0;
#elif !MICROBIT_CODAL
    return dalService ? dalService->command(slot) : 0;
#else
    return 0;
#endif
}

//%
int takeTone() {
#if MICROBIT_CODAL && CONFIG_ENABLED(DEVICE_BLE)
    return service ? service->takeTone() : -1;
#elif !MICROBIT_CODAL
    return dalService ? dalService->takeTone() : -1;
#else
    return -1;
#endif
}

//%
void playTone(int freq, int ms) {
#if MICROBIT_CODAL && CONFIG_ENABLED(DEVICE_BLE)
    // Drive the buzzer on P0 straight through PWM1, bypassing
    // CODAL's pin/PWM allocator: pins.analogPitch faulted with
    // panic 070 as soon as a tone was requested, most likely
    // because the allocator handed the tone the PWM2 instance
    // this firmware already drives directly for the glow lamps
    // (or clashed with the SoftDevice some other way). PWM1 is
    // used by nothing else in this firmware. A frequency of 0
    // stops the current tone; a duration of 0 leaves it playing
    // until the next call.
    if (freq <= 0) {
        NRF_PWM1->TASKS_STOP = 1;
        NRF_PWM1->ENABLE = 0;
        NRF_PWM1->PSEL.OUT[0] = 0xffffffffu;
        return;
    }
    // Smallest prescaler that keeps the period inside the
    // 15-bit countertop at this frequency.
    uint32_t prescaler = 0;
    uint32_t ticks = 16000000u;
    while (prescaler < 7 && ticks / (uint32_t)freq > 32767u) {
        prescaler++;
        ticks >>= 1;
    }
    const uint32_t top = ticks / (uint32_t)freq;
    static uint16_t duty[256];
    for (int i = 0; i < 256; ++i) {
        duty[i] = (uint16_t)(0x8000u | (top / 2));
    }
    auto *pin = pxt::getPin(100); // DigitalPin.P0 == 100
    const uint32_t name = pin ? (uint32_t)pin->name : 2;
    NRF_PWM1->TASKS_STOP = 1;
    NRF_PWM1->ENABLE = 0;
    NRF_PWM1->PSEL.OUT[0] = name >= 32 ? (0x20u | (name - 32)) : name;
    NRF_PWM1->PSEL.OUT[1] = 0xffffffffu;
    NRF_PWM1->PSEL.OUT[2] = 0xffffffffu;
    NRF_PWM1->PSEL.OUT[3] = 0xffffffffu;
    NRF_PWM1->MODE = 0; // up counter
    NRF_PWM1->PRESCALER = prescaler;
    NRF_PWM1->COUNTERTOP = top;
    NRF_PWM1->DECODER = 0; // common load
    // Two sequences of 256 identical duty values, looped the
    // maximum number of times: effectively endless playback
    // until stopped below, with no interrupts and no heap.
    NRF_PWM1->LOOP = 32767;
    NRF_PWM1->SHORTS = 0;
    NRF_PWM1->SEQ[0].PTR = (uint32_t)duty;
    NRF_PWM1->SEQ[0].CNT = 256;
    NRF_PWM1->SEQ[0].REFRESH = 0;
    NRF_PWM1->SEQ[0].ENDDELAY = 0;
    NRF_PWM1->SEQ[1].PTR = (uint32_t)duty;
    NRF_PWM1->SEQ[1].CNT = 256;
    NRF_PWM1->SEQ[1].REFRESH = 0;
    NRF_PWM1->SEQ[1].ENDDELAY = 0;
    NRF_PWM1->ENABLE = 1;
    NRF_PWM1->TASKS_SEQSTART[0] = 1;
    if (ms > 0) {
        pxt::uBit.sleep(ms);
        NRF_PWM1->TASKS_STOP = 1;
        NRF_PWM1->ENABLE = 0;
        NRF_PWM1->PSEL.OUT[0] = 0xffffffffu;
    }
#elif !MICROBIT_CODAL
    if (freq <= 0) {
        uBit.io.P0.setAnalogValue(0);
        return;
    }
    uBit.io.P0.setAnalogPeriodUs(1000000 / freq);
    uBit.io.P0.setAnalogValue(512);
    if (ms > 0) {
        uBit.sleep(ms);
        uBit.io.P0.setAnalogValue(0);
    }
#else
    (void)freq;
    (void)ms;
#endif
}

//%
void publish(pxt::Buffer frame) {
#if MICROBIT_CODAL && CONFIG_ENABLED(DEVICE_BLE)
    if (service) {
        service->publish(frame);
    }
#elif !MICROBIT_CODAL
    if (dalService) {
        dalService->publish(frame);
    }
#endif
}

} // namespace LegacyBle
