#ifndef SVMS_SYSEX_H
#define SVMS_SYSEX_H

#include "events/EventCompile.h"

#include <cstdint>

namespace svms {

inline uint32_t MakeMidiControlChange(uint8_t channel, uint8_t controller,
                                      uint8_t value) noexcept {
    return static_cast<uint32_t>(0xb0u | (channel & 0x0fu)) |
        (static_cast<uint32_t>(controller & 0x7fu) << 8u) |
        (static_cast<uint32_t>(value & 0x7fu) << 16u);
}

inline uint32_t MakeMidiProgramChange(uint8_t channel,
                                      uint8_t program) noexcept {
    return static_cast<uint32_t>(0xc0u | (channel & 0x0fu)) |
        (static_cast<uint32_t>(program & 0x7fu) << 8u);
}

// Yamaha XG, from an SMF SysEx payload. The initial F0 byte is not stored in an SMF
// event, while the terminating F7 normally is.
template <typename Emit>
bool TranslateXGSystemExclusivePayload(const uint8_t* data, uint32_t size,
                                       Emit&& emit) {
    if (!data || size < 8u || data[size - 1u] != 0xf7u ||
        data[0] != 0x43u || data[2] != 0x4cu) {
        return false;
    }

    const uint8_t addressHigh = data[3] & 0x7fu;
    const uint8_t addressMiddle = data[4] & 0x7fu;
    const uint8_t addressLow = data[5] & 0x7fu;
    const uint32_t payloadSize = size - 7u;
    const uint8_t* payload = data + 6u;

    if (addressHigh == 0x00u && addressMiddle == 0x00u) {
        if ((addressLow == 0x7eu || addressLow == 0x7fu) &&
            payload[0] == 0u) {
            emit(kInternalResetMessage);
            return true;
        }
        if (addressLow == 0x04u) {
            emit(MakeInternalMasterVolumeMessage(
                static_cast<uint16_t>(payload[0] & 0x7fu) * 129u));
            return true;
        }
        if (addressLow == 0x06u && payload[0] >= 40u &&
            payload[0] <= 88u) {
            emit(MakeInternalMasterTransposeMessage(payload[0]));
            return true;
        }
        if (addressLow == 0x00u && payloadSize >= 4u) {
            // XG MASTER TUNE is four nibbles forming 0x0000..0x07ff,
            // centered at 0x0400 and measured in tenths of a cent. Convert
            // once into the engine's higher-resolution centered 14-bit unit.
            const uint16_t raw = static_cast<uint16_t>(
                ((payload[0] & 0x0fu) << 12u) |
                ((payload[1] & 0x0fu) << 8u) |
                ((payload[2] & 0x0fu) << 4u) |
                (payload[3] & 0x0fu));
            if (raw <= 0x07ffu) {
                const int32_t delta = static_cast<int32_t>(raw) - 0x0400;
                const int32_t scaled = delta >= 0
                    ? (delta * 8192 + 500) / 1000
                    : (delta * 8192 - 500) / 1000;
                const int32_t centered = scaled + 8192;
                const uint16_t value14 = static_cast<uint16_t>(
                    centered < 0 ? 0 : (centered > 16383 ? 16383 : centered));
                emit(MakeInternalMasterFineTuneMessage(value14));
            }
            return true;
        }
        return true;
    }

    if (addressHigh != 0x08u || addressMiddle >= kChannelCount)
        return true;

    const uint8_t channel = addressMiddle;
    uint8_t parameter = addressLow;
    for (uint32_t index = 0u; index < payloadSize; ++index, ++parameter) {
        const uint8_t value = payload[index] & 0x7fu;
        switch (parameter) {
            case 0x01u:
                emit(MakeMidiControlChange(channel, 0u, value));
                break;
            case 0x02u:
                emit(MakeMidiControlChange(channel, 32u, value));
                break;
            case 0x03u:
                emit(MakeMidiProgramChange(channel, value));
                break;
            case 0x05u:
                emit(MakeMidiControlChange(channel,
                    value == 0u ? 126u : 127u, 0u));
                break;
            case 0x07u:
                emit(MakeInternalRhythmPartMessage(
                    channel, value == 0u ? 0u :
                        static_cast<uint8_t>(value > 2u ? 1u : value)));
                break;
            case 0x08u:
                if (value >= 40u && value <= 88u) {
                    emit(MakeMidiControlChange(channel, 101u, 0u));
                    emit(MakeMidiControlChange(channel, 100u, 2u));
                    emit(MakeMidiControlChange(channel, 6u, value));
                    emit(MakeMidiControlChange(channel, 101u, 127u));
                    emit(MakeMidiControlChange(channel, 100u, 127u));
                }
                break;
            case 0x0bu:
                emit(MakeMidiControlChange(channel, 7u, value));
                break;
            case 0x0eu:
                emit(MakeMidiControlChange(
                    channel, 10u, value == 0u ? 64u : value));
                break;
            default:
                break;
        }
    }
    return true;
}

// Translate an SMF SysEx payload (GM, GS or XG; the bytes after F0, F7 included)
// into engine messages. False: not one of those.
template <typename Emit>
bool TranslateSystemExclusivePayload(const uint8_t* data, uint32_t size,
                                     Emit&& emit) {
    if (!data || size < 5u || data[size - 1u] != 0xf7u) return false;

    // Universal non-realtime mode messages: GM1 on/off and GM2 on.  MSGS
    // returns to its basic GM/GS state for these, just as it does for GS
    // Reset. Device ID is intentionally accepted as either broadcast or a
    // concrete 7-bit device number.
    if (data[0] == 0x7eu && data[2] == 0x09u && data[3] >= 0x01u && data[3] <= 0x03u) {
        emit(kInternalResetMessage);
        return true;
    }
    // Universal realtime Master Volume (14-bit, LSB then MSB) and Fine/Coarse
    // Tuning: fine is the MIDI Tuning Standard's centered 14-bit value, coarse
    // shares XG's centered 7-bit semitones.
    if (size >= 6u && data[0] == 0x7fu && data[2] == 0x04u) {
        const uint16_t value = static_cast<uint16_t>(
            (data[4] & 0x7fu) | ((data[5] & 0x7fu) << 7u));
        if (size >= 7u && data[3] == 0x01u) {
            emit(MakeInternalMasterVolumeMessage(value));
            return true;
        }
        if (size >= 7u && data[3] == 0x03u) {
            emit(MakeInternalMasterFineTuneMessage(value));
            return true;
        }
        if (data[3] == 0x04u) {
            emit(MakeInternalMasterTransposeMessage(data[4] & 0x7fu));
            return true;
        }
    }

    // Roland GS Data Set 1 (DT1).  Verify the Roland checksum, then map the
    // MSGS-relevant system and part parameters onto exact-frame engine/MIDI
    // events. Bulk packets work too because the 7-bit GS address advances
    // for every data byte.
    if (size >= 10u && data[0] == 0x41u && data[2] == 0x42u && data[3] == 0x12u) {
        uint32_t checksumSum = 0u;
        for (uint32_t i = 4u; i + 1u < size; ++i)
            checksumSum += data[i] & 0x7fu;
        if ((checksumSum & 0x7fu) != 0u) return true;

        uint8_t address0 = data[4] & 0x7fu;
        uint8_t address1 = data[5] & 0x7fu;
        uint8_t address2 = data[6] & 0x7fu;
        const uint32_t dataEnd = size - 2u; // checksum, F7
        for (uint32_t i = 7u; i < dataEnd; ++i) {
            const uint8_t value = data[i] & 0x7fu;
            if (address0 == 0x40u && address1 == 0x00u) {
                if (address2 == 0x7fu && value == 0u) {
                    emit(kInternalResetMessage);
                } else if (address2 == 0x04u) {
                    emit(MakeInternalMasterVolumeMessage(
                        static_cast<uint16_t>(value * 129u)));
                }
            } else if (address0 == 0x40u && (address1 & 0x70u) == 0x10u) {
                const uint8_t part = address1 & 0x0fu;
                const uint8_t channel = part == 0u ? 9u
                    : (part <= 9u ? static_cast<uint8_t>(part - 1u) : part);
                const auto cc = [&](uint8_t controller, uint8_t to) {
                    emit(MakeMidiControlChange(channel, controller, to));
                };
                switch (address2) {
                    case 0x00u: cc(0u, value); break;
                    case 0x01u: emit(MakeMidiProgramChange(channel, value)); break;
                    case 0x10u:   // bend range: 40 is none, 58 two octaves
                        if (value >= 0x40u && value <= 0x58u) {
                            cc(101u, 0u);
                            cc(100u, 0u);
                            cc(6u, static_cast<uint8_t>(value - 0x40u));
                            cc(38u, 0u);
                            cc(101u, 127u);
                            cc(100u, 127u);
                        }
                        break;
                    case 0x15u:
                        emit(MakeInternalRhythmPartMessage(channel, value));
                        break;
                    case 0x19u: cc(7u, value); break;
                    case 0x1cu: cc(10u, value == 0u ? 64u : value); break;
                    default: break;
                }
            }

            if (++address2 == 0x80u) {
                address2 = 0u;
                if (++address1 == 0x80u) {
                    address1 = 0u;
                    address0 = static_cast<uint8_t>((address0 + 1u) & 0x7fu);
                }
            }
        }
        return true;
    }

    return TranslateXGSystemExclusivePayload(data, size, static_cast<Emit&&>(emit));
}

template <typename Emit>
bool TranslateSystemExclusive(const uint8_t* data, uint32_t size,
                              Emit&& emit) {
    if (!data || size < 6u || data[0] != 0xf0u)
        return false;
    return TranslateSystemExclusivePayload(
        data + 1u, size - 1u, static_cast<Emit&&>(emit));
}

} // namespace svms

#endif
