#include <cstdlib>
#include <cstring>
#include <esp_log.h>
#include "runtime_hooks.h"

static constexpr const char* TAG = "RuntimeHooks";
static RuntimeLifecycleHooks s_hooks;

void RuntimeHooksInstall(const RuntimeLifecycleHooks& hooks) {
    using Entry = void (*)();
    static_assert(sizeof(hooks) % sizeof(Entry) == 0);
    Entry entries[sizeof(hooks) / sizeof(Entry)];
    std::memcpy(entries, &hooks, sizeof(hooks));
    for (unsigned i = 0; i < sizeof(entries) / sizeof(entries[0]); ++i) {
        if (entries[i] == nullptr) {
            ESP_LOGE(TAG, "operation=install entry=%u result=missing", i);
            std::abort();
        }
    }
    s_hooks = hooks;
}

const RuntimeLifecycleHooks& RuntimeHooks() {
    return s_hooks;
}
