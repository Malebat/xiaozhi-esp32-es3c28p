#include "sd_card.h"

#include <dirent.h>
#include <sys/stat.h>

#include <driver/sdmmc_host.h>
#include <esp_log.h>
#include <esp_vfs_fat.h>
#include <sdmmc_cmd.h>

#define TAG "Es3c28pSdCard"

SdCard::SdCard(gpio_num_t clk, gpio_num_t cmd, gpio_num_t d0, gpio_num_t d1, gpio_num_t d2,
               gpio_num_t d3)
    : clk_(clk), cmd_(cmd), d0_(d0), d1_(d1), d2_(d2), d3_(d3) {}

SdCard::~SdCard() { Unmount(); }

esp_err_t SdCard::Mount(const std::string& mount_point) {
    if (mounted_) {
        return ESP_OK;
    }

    mount_point_ = mount_point;

    esp_vfs_fat_sdmmc_mount_config_t mount_config = {};
    mount_config.format_if_mount_failed = false;
    mount_config.max_files = 5;
    mount_config.allocation_unit_size = 16 * 1024;

    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    // Stage 1 bring-up: start at the probing frequency; raise to high speed
    // only after the 4-bit SDMMC routing is validated on real hardware.
    host.max_freq_khz = SDMMC_FREQ_PROBING;

    sdmmc_slot_config_t slot_config = SDMMC_SLOT_CONFIG_DEFAULT();
    slot_config.width = 4;
    slot_config.clk = clk_;
    slot_config.cmd = cmd_;
    slot_config.d0 = d0_;
    slot_config.d1 = d1_;
    slot_config.d2 = d2_;
    slot_config.d3 = d3_;
    slot_config.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;

    // While polling for a card insertion, the SDMMC/FATFS drivers log an error for every
    // probe. Keep the first failure at warning level and silence the repeated driver
    // noise so that log output stays readable.
    const bool quiet_retry = failure_logged_;
    static const char* const kDriverTags[] = {"sdmmc_common", "sdmmc_io", "vfs_fat_sdmmc",
                                              "SD_HOST", "gpio"};
    esp_log_level_t saved_levels[sizeof(kDriverTags) / sizeof(kDriverTags[0])] = {};
    if (quiet_retry) {
        for (size_t i = 0; i < sizeof(kDriverTags) / sizeof(kDriverTags[0]); ++i) {
            saved_levels[i] = esp_log_level_get(kDriverTags[i]);
            esp_log_level_set(kDriverTags[i], ESP_LOG_NONE);
        }
    }

    sdmmc_card_t* card = nullptr;
    esp_err_t ret =
        esp_vfs_fat_sdmmc_mount(mount_point_.c_str(), &host, &slot_config, &mount_config, &card);

    if (quiet_retry) {
        for (size_t i = 0; i < sizeof(kDriverTags) / sizeof(kDriverTags[0]); ++i) {
            esp_log_level_set(kDriverTags[i], saved_levels[i]);
        }
    }

    if (ret != ESP_OK) {
        if (!failure_logged_) {
            ESP_LOGW(TAG, "Failed to mount SD card at %s: %s", mount_point_.c_str(),
                     esp_err_to_name(ret));
            ESP_LOGI(TAG, "Waiting for a card to be inserted");
            failure_logged_ = true;
        } else {
            ESP_LOGD(TAG, "SD card still absent: %s", esp_err_to_name(ret));
        }
        mounted_ = false;
        card_ = nullptr;
        return ret;
    }

    card_ = card;
    mounted_ = true;
    failure_logged_ = false;
    sdmmc_card_print_info(stdout, card);
    ESP_LOGI(TAG, "SD card mounted at %s", mount_point_.c_str());
    return ESP_OK;
}

bool SdCard::CheckPresent() {
    if (!mounted_ || card_ == nullptr) {
        return false;
    }
    return sdmmc_get_status(static_cast<sdmmc_card_t*>(card_)) == ESP_OK;
}

esp_err_t SdCard::Unmount() {
    if (!mounted_) {
        return ESP_OK;
    }

    // esp_vfs_fat_sdcard_unmount releases the FATFS volume, the card structure and the
    // SDMMC host before unregistering the VFS path, so the mount state must be cleared
    // even if the final unregister step fails; otherwise the stale card pointer would
    // be reused or the volume could never be remounted.
    sdmmc_card_t* card = static_cast<sdmmc_card_t*>(card_);
    mounted_ = false;
    card_ = nullptr;

    esp_err_t ret = esp_vfs_fat_sdcard_unmount(mount_point_.c_str(), card);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "Failed to unmount SD card: %s", esp_err_to_name(ret));
        return ret;
    }

    ESP_LOGI(TAG, "SD card unmounted");
    return ESP_OK;
}
