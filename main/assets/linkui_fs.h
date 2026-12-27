#pragma once

#include <cstddef>
#include <cstdint>

void LinkuiRegisterIcons();
bool LinkuiLookup(const char* name, const uint8_t** data, size_t* size);
