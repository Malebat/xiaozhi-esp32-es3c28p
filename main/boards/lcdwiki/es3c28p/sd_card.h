#ifndef ES3C28P_SD_CARD_H
#define ES3C28P_SD_CARD_H

#include <driver/gpio.h>
#include <esp_err.h>

#include <string>

class SdCard {
public:
    SdCard(gpio_num_t clk, gpio_num_t cmd, gpio_num_t d0, gpio_num_t d1, gpio_num_t d2,
           gpio_num_t d3);
    ~SdCard();

    esp_err_t Mount(const std::string& mount_point = "/sdcard");
    esp_err_t Unmount();
    bool IsMounted() const { return mounted_; }
    bool CheckPresent();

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
};

#endif  // ES3C28P_SD_CARD_H
