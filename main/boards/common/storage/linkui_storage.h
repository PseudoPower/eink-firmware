#pragma once
#include <esp_err.h>

// Validate the stock layout and start an empty, boot-local NVS.
esp_err_t LinkuiInitStorage();
