#pragma once
#include "auditor.hpp"
#include "esp_err.h"
// `c` holds auditor::DAYS references, one per compartment.
esp_err_t load_settings(auditor::Settings &s, auditor::Calibration *c);
esp_err_t save_settings(const auditor::Settings &s);
// An uncalibrated reference (has_empty false) erases that day's key.
esp_err_t save_calibration(int day, const auditor::Calibration &c);
