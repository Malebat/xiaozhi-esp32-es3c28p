#ifndef ES3C28P_SD_CARD_H
#define ES3C28P_SD_CARD_H

#include <driver/gpio.h>
#include <esp_err.h>

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

struct SdFileEntry {
    std::string name;
    bool is_dir = false;
    uint32_t size = 0;
};

class SdCard {
public:
    SdCard(gpio_num_t clk, gpio_num_t cmd, gpio_num_t d0, gpio_num_t d1, gpio_num_t d2,
           gpio_num_t d3);
    ~SdCard();

    esp_err_t Mount(const std::string& mount_point = "/sdcard");
    esp_err_t Unmount();
    bool IsMounted() const;
    bool CheckPresent();

    // Directory listing (directories first, then case-insensitive by name).
    // audio_only keeps only .wav/.mp3 files in that directory.
    std::vector<SdFileEntry> ListDir(const std::string& path, bool audio_only = false,
                                     size_t max_entries = 64);
    // Recursively list .wav/.mp3 files up to 2 folder levels below `path`
    // (root files, files in level-1 and level-2 subfolders), sorted by path.
    std::vector<std::string> ListAudioFiles(const std::string& path = "/sdcard",
                                            size_t max_entries = 64);
    // List subdirectories up to 2 folder levels below `path` (sorted by path).
    std::vector<std::string> ListDirs(const std::string& path = "/sdcard", size_t max_entries = 64);

    static bool HasAudioExtension(const std::string& name);

    // File access made by the player/event logger must hold this mutex across
    // fopen/fread/fseek/fclose so it cannot race with Unmount()/Mount().
    std::recursive_mutex& Mutex() { return mutex_; }

private:
    gpio_num_t clk_;
    gpio_num_t cmd_;
    gpio_num_t d0_;
    gpio_num_t d1_;
    gpio_num_t d2_;
    gpio_num_t d3_;
    std::string mount_point_;
    bool mounted_ = false;
    bool failure_logged_ = false;
    void* card_ = nullptr;
    mutable std::recursive_mutex mutex_;
};

#endif  // ES3C28P_SD_CARD_H
