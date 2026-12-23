#ifndef _ES3C28P_DISPLAY_H_
#define _ES3C28P_DISPLAY_H_

#include "display/lcd_display.h"

class Es3c28pDisplay : public SpiLcdDisplay {
public:
    using SpiLcdDisplay::SpiLcdDisplay;

    void SetupUI() override;
    void UpdateStatusBar(bool update_all = false) override;

private:
    lv_obj_t* battery_percent_label_ = nullptr;
    lv_obj_t* temperature_label_ = nullptr;
    int64_t last_telemetry_update_us_ = 0;

    static void OnTap(lv_event_t* event);
};

#endif  // _ES3C28P_DISPLAY_H_
