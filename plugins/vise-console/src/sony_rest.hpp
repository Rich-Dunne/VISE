#pragma once

#include <cstddef>
#include <cstdint>

namespace vise::console {

// Rewrites a PlayStation pad's HID input report (report id first) so that it
// reads at rest: sticks centred, triggers released, no buttons, d-pad centred.
// For runners that read DualShock 4 and DualSense pads straight from HID
// (ReVIctory, and LarpCity and Vodka without SDL3); layouts as Linux's
// hid-playstation and hid-sony drivers read them. Returns false for reports it
// does not know, which it leaves alone.
//
// Report 0x01 has two layouts with the same id: the DualSense's USB report
// (sticks, triggers, counter, buttons; 64 bytes) and the DualShock 4's and the
// DualSense's short Bluetooth one (sticks, buttons, triggers; Windows pads the
// latter to 78 bytes). `dualsense` says which pad sent it.
inline uint32_t sonyCrc32(const uint8_t* data, size_t size, uint32_t crc = 0xFFFFFFFFu)
{
    for (size_t i = 0; i < size; ++i) {
        crc ^= data[i];
        for (int bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    return crc;
}

inline bool restSonyReport(uint8_t* r, size_t size, bool dualsense)
{
    constexpr uint8_t centre = 0x80, hatCentre = 0x08;
    constexpr size_t crcAt = 74, btSize = 78; // Bluetooth full reports end in a CRC-32.
    if (!r || size == 0)
        return false;
    auto sticks = [r](size_t at) {
        for (size_t i = 0; i < 4; ++i)
            r[at + i] = centre;
    };
    auto sign = [r, size] {
        if (size < btSize)
            return;
        const uint8_t prefix = 0xA1; // Bluetooth input reports are summed after this byte.
        const uint32_t crc = ~sonyCrc32(r, crcAt, sonyCrc32(&prefix, 1));
        for (size_t i = 0; i < 4; ++i)
            r[crcAt + i] = static_cast<uint8_t>(crc >> (8 * i));
    };
    switch (r[0]) {
    case 0x01:
        if (size < 11)
            return false;
        sticks(1);
        if (dualsense && size < 78) { // DualSense USB: triggers at 5, buttons at 8.
            r[5] = r[6] = 0;
            r[8] = hatCentre;
            r[9] = r[10] = 0;
        } else { // DualShock 4, DualSense short Bluetooth: buttons at 5, triggers at 8.
            r[5] = hatCentre;
            r[6] = 0;
            r[7] &= 0xFC; // Keep the report counter, drop PS and touchpad click.
            r[8] = r[9] = 0;
        }
        return true;
    case 0x31: // DualSense Bluetooth full: sticks at 2, triggers, counter, buttons.
        if (size < 12)
            return false;
        sticks(2);
        r[6] = r[7] = 0;
        r[9] = hatCentre;
        r[10] = r[11] = 0;
        sign();
        return true;
    case 0x11: // DualShock 4 Bluetooth full: sticks at 3, buttons, triggers.
        if (size < 12)
            return false;
        sticks(3);
        r[7] = hatCentre;
        r[8] = r[9] = 0;
        r[10] = r[11] = 0;
        sign();
        return true;
    default:
        return false;
    }
}

} // namespace vise::console
