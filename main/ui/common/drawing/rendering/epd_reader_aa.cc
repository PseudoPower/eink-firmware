#include "epd_reader_aa.h"
#include "ui/common/drawing/adapter/epd_refresh.h"

static bool s_enabled = false;

bool EpdReaderAaEnabled() {
    return s_enabled;
}

void EpdSetReaderAaEnabled(bool enabled) {
    s_enabled = enabled;
    EpdSetGlyphAa(enabled);
}
