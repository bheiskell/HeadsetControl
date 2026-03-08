#pragma once
#include "../result_types.hpp"
#include "corsair_device.hpp"
#include "hidapi.h"
#include <array>
#include <cstdint>
#include <string_view>

using namespace std::string_view_literals;

namespace headsetcontrol {

/**
 * @brief Corsair Virtuoso SE
 *
 * Supports wired (PID 0x0a3d) and wireless dongle (PID 0x0a3e) modes.
 * Uses the Bragi protocol on interface 4 with Report ID 0x02 (output)
 * and 0x01 (input).
 *
 * Wired mode (0x0a3d): commands go to endpoint 0x08 (direct)
 * Wireless mode (0x0a3e): commands go to endpoint 0x09 (forwarded to headset)
 *
 * No initialization sequence required for GET queries.
 * SET commands require entering software mode first.
 */
class CorsairVirtuoso : public CorsairDevice {
public:
    static constexpr std::array<uint16_t, 2> SUPPORTED_PRODUCT_IDS { 0x0a3d, 0x0a3e };

    std::vector<uint16_t> getProductIds() const override
    {
        return { SUPPORTED_PRODUCT_IDS.begin(), SUPPORTED_PRODUCT_IDS.end() };
    }

    std::string_view getDeviceName() const override
    {
        return "Corsair Virtuoso SE"sv;
    }

    constexpr int getCapabilities() const override
    {
        return B(CAP_BATTERY_STATUS) | B(CAP_LIGHTS);
    }

    constexpr capability_detail
    getCapabilityDetail(enum capabilities cap) const override
    {
        return { .usagepage = 0, .usageid = 0, .interface_id = 4 };
    }

    Result<BatteryResult> getBattery(hid_device* device_handle) override
    {
        uint8_t endpoint = detectEndpoint(device_handle);

        // For wireless, check if headset is connected before waiting for timeout
        if (endpoint == ENDPOINT_WIRELESS) {
            auto online = isHeadsetOnline(device_handle);
            if (!online) {
                return online.error();
            }
            if (!online.value()) {
                return DeviceError::deviceOffline("Headset not connected");
            }
        }

        // Query battery level (Bragi property 0x0f)
        std::array<uint8_t, MSG_SIZE> battery_request {
            REPORT_ID_OUT, endpoint, BRAGI_GET, BRAGI_BATTERY_LEVEL
        };

        if (auto result = writeHID(device_handle, battery_request); !result) {
            return result.error();
        }

        std::array<uint8_t, MSG_SIZE> battery_response {};
        auto read_result = readHIDTimeout(device_handle, battery_response, WIRELESS_TIMEOUT);

        if (!read_result) {
            if (read_result.error().code == DeviceError::Code::Timeout) {
                return DeviceError::deviceOffline(
                    "Headset not connected");
            }
            return read_result.error();
        }

        // Check for error response
        if (battery_response[3] != 0x00) {
            return DeviceError::protocolError("Battery query returned error");
        }

        // Parse battery: bytes 4-5 as 16-bit LE, divide by 10
        uint16_t raw_level = (battery_response[5] << 8) | battery_response[4];
        int level          = static_cast<int>(raw_level / 10);

        // Query charging status (Bragi property 0x10)
        std::array<uint8_t, MSG_SIZE> charge_request {
            REPORT_ID_OUT, endpoint, BRAGI_GET, BRAGI_BATTERY_STATUS
        };

        enum battery_status status = BATTERY_AVAILABLE;

        if (auto result = writeHID(device_handle, charge_request); result) {
            std::array<uint8_t, MSG_SIZE> charge_response {};
            auto charge_read = readHIDTimeout(device_handle, charge_response, WIRELESS_TIMEOUT);

            if (charge_read && charge_response[3] == 0x00) {
                // 0x01 = plugged in (charging), 0x02 = not plugged in
                if (charge_response[4] == 0x01) {
                    status = BATTERY_CHARGING;
                }
            }
        }

        return BatteryResult {
            .level_percent = level,
            .status        = status,
            .raw_data      = std::vector<uint8_t>(battery_response.begin(),
                     battery_response.end()),
        };
    }

    Result<LightsResult> setLights(hid_device* device_handle, bool on) override
    {
        uint8_t endpoint = detectEndpoint(device_handle);

        if (on) {
            // Set brightness to max in software mode, then restore hardware mode
            auto mode_result = bragiSet(device_handle, endpoint, BRAGI_MODE, 0x02);
            if (!mode_result) {
                return mode_result.error();
            }

            auto brightness_result = bragiSet(device_handle, endpoint,
                BRAGI_BRIGHTNESS, 1000);
            if (!brightness_result) {
                return brightness_result.error();
            }

            auto hw_result = bragiSet(device_handle, endpoint, BRAGI_MODE, 0x01);
            if (!hw_result) {
                return hw_result.error();
            }
        } else {
            // Enter software mode, then set brightness to 0
            auto mode_result = bragiSet(device_handle, endpoint, BRAGI_MODE, 0x02);
            if (!mode_result) {
                return mode_result.error();
            }

            auto brightness_result = bragiSet(device_handle, endpoint,
                BRAGI_BRIGHTNESS, 0x00);
            if (!brightness_result) {
                return brightness_result.error();
            }
        }

        return LightsResult { .enabled = on };
    }

    Result<CapabilityInfo> getCapabilityInfo(enum capabilities cap) override
    {
        auto info = HIDDevice::getCapabilityInfo(cap);
        if (!info)
            return info;

        if (cap == CAP_LIGHTS) {
            info->parameter = CapabilityInfo::BoolParam {};
        }

        return info;
    }

private:
    static constexpr uint8_t REPORT_ID_OUT            = 0x02;
    static constexpr uint8_t BRAGI_SET                = 0x01;
    static constexpr uint8_t BRAGI_GET                = 0x02;
    static constexpr uint8_t BRAGI_BRIGHTNESS         = 0x02;
    static constexpr uint8_t BRAGI_MODE               = 0x03;
    static constexpr uint8_t BRAGI_BATTERY_LEVEL      = 0x0f;
    static constexpr uint8_t BRAGI_BATTERY_STATUS     = 0x10;
    static constexpr uint8_t BRAGI_PID                = 0x12;
    static constexpr uint8_t BRAGI_SUBDEVICE_BITFIELD = 0x36;
    static constexpr uint8_t ENDPOINT_WIRED           = 0x08;
    static constexpr uint8_t ENDPOINT_WIRELESS        = 0x09;
    static constexpr uint8_t MSG_SIZE                 = 64;
    static constexpr int WIRELESS_TIMEOUT             = 2000;

    /**
     * @brief Detect whether to use wired or wireless endpoint.
     *
     * PID 0x0a3d = wired (endpoint 0x08), PID 0x0a3e = wireless (endpoint 0x09).
     * We query the receiver's PID via endpoint 0x08 to determine which mode.
     */
    uint8_t detectEndpoint(hid_device* device_handle) const
    {
        std::array<uint8_t, MSG_SIZE> pid_request {
            REPORT_ID_OUT, ENDPOINT_WIRED, BRAGI_GET, BRAGI_PID
        };

        if (auto result = writeHID(device_handle, pid_request); !result) {
            return ENDPOINT_WIRED; // fallback
        }

        std::array<uint8_t, MSG_SIZE> pid_response {};
        auto read_result = readHIDTimeout(device_handle, pid_response, WIRELESS_TIMEOUT);

        if (!read_result || pid_response[3] != 0x00) {
            return ENDPOINT_WIRED; // fallback
        }

        uint16_t pid = (pid_response[5] << 8) | pid_response[4];

        // 0x0a3e = wireless dongle, use headset endpoint
        if (pid == 0x0a3e) {
            return ENDPOINT_WIRELESS;
        }

        return ENDPOINT_WIRED;
    }

    /**
     * @brief Check if headset is connected via subdevice bitfield.
     *
     * Queries property 0x36 on the receiver endpoint (0x08) which responds
     * immediately even when the headset is off. Returns 0x00 when headset
     * is disconnected, 0x02 when connected.
     */
    Result<bool> isHeadsetOnline(hid_device* device_handle) const
    {
        std::array<uint8_t, MSG_SIZE> request {
            REPORT_ID_OUT, ENDPOINT_WIRED, BRAGI_GET, BRAGI_SUBDEVICE_BITFIELD
        };

        if (auto result = writeHID(device_handle, request); !result) {
            return result.error();
        }

        std::array<uint8_t, MSG_SIZE> response {};
        auto read_result = readHIDTimeout(device_handle, response, WIRELESS_TIMEOUT);

        if (!read_result) {
            return read_result.error();
        }

        if (response[3] != 0x00) {
            return DeviceError::protocolError("Subdevice query returned error");
        }

        // 0x00 = no headset, 0x02 = headset connected
        return response[4] != 0x00;
    }

    /**
     * @brief Send a Bragi SET command with a 16-bit LE value.
     *
     * Software mode must already be active for brightness/lighting SETs,
     * but mode changes (property 0x03) work directly.
     */
    Result<void> bragiSet(hid_device* device_handle, uint8_t endpoint,
        uint8_t property, uint16_t value) const
    {
        std::array<uint8_t, MSG_SIZE> request {
            REPORT_ID_OUT, endpoint, BRAGI_SET, property,
            0x00,
            static_cast<uint8_t>(value & 0xFF),
            static_cast<uint8_t>((value >> 8) & 0xFF)
        };

        if (auto result = writeHID(device_handle, request); !result) {
            return result.error();
        }

        std::array<uint8_t, MSG_SIZE> response {};
        auto read_result = readHIDTimeout(device_handle, response, WIRELESS_TIMEOUT);

        if (!read_result) {
            return read_result.error();
        }

        if (response[3] != 0x00) {
            return DeviceError::protocolError("Bragi SET command failed");
        }

        return {};
    }
};
} // namespace headsetcontrol
