#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace app {

using CabinetSettings = std::array<uint8_t, 128>;

inline uint16_t cabinet_checksum(const uint8_t *data, std::size_t size) {
    uint16_t crc = 0;
    for (std::size_t i = 0; i < size; ++i) {
        crc ^= uint16_t(data[i]) << 8;
        for (int bit = 0; bit < 8; ++bit)
            crc = uint16_t((crc & 0x8000) ? (crc << 1) ^ 0x1021 : crc << 1);
    }
    return crc;
}

inline bool valid_cabinet_settings(const uint8_t *settings) {
    const uint16_t stored = uint16_t(settings[8]) | uint16_t(settings[9] << 8);
    return settings[0] == 'S' && settings[1] == 'E' && settings[2] == 'G' && settings[3] == 'A' &&
           stored == cabinet_checksum(settings + 10, 118);
}

inline void update_cabinet_checksum(uint8_t *data) {
    const uint16_t crc = cabinet_checksum(data + 10, 118);
    data[8] = uint8_t(crc);
    data[9] = uint8_t(crc >> 8);
}

inline bool configure_online_cabinet(CabinetSettings &settings, std::vector<uint8_t> &backup,
                                     bool master, int car_number) {
    if (!valid_cabinet_settings(settings.data()) || backup.size() < 256 || car_number < 1 || car_number > 8)
        return false;
    auto apply = [master, car_number](uint8_t *data) {
        data[0x0b] = data[0x7c] = master ? 1 : 2;
        data[0x0c] = uint8_t(car_number - 1);
        update_cabinet_checksum(data);
    };
    apply(settings.data());
    for (std::size_t offset : {std::size_t(0), std::size_t(128)}) {
        uint8_t *copy = backup.data() + offset;
        if (!valid_cabinet_settings(copy)) std::copy(settings.begin(), settings.end(), copy);
        else apply(copy);
    }
    return true;
}

inline bool restore_online_cabinet(CabinetSettings &settings, std::vector<uint8_t> &backup,
                                    const CabinetSettings &original, const std::array<uint8_t, 256> &original_backup) {
    if (backup.size() < original_backup.size()) return false;
    auto restore = [](uint8_t *current, const uint8_t *before) {
        if (!valid_cabinet_settings(before) || !valid_cabinet_settings(current)) {
            std::copy_n(before, 128, current);
            return;
        }
        for (std::size_t offset : {std::size_t(0x0b), std::size_t(0x0c), std::size_t(0x7c)}) current[offset] = before[offset];
        update_cabinet_checksum(current);
    };
    restore(settings.data(), original.data());
    for (std::size_t offset : {std::size_t(0), std::size_t(128)})
        restore(backup.data() + offset, original_backup.data() + offset);
    return true;
}

} // namespace app
