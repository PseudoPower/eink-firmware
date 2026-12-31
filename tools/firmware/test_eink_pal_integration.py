#!/usr/bin/env python3
"""Host ASan+UBSan integration test for eink-firmware ESP32 PAL + inkbook + ibreader + libweread + weread-app."""

import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
INKBOOK = ROOT / "external/inkbook"
IBREADER = ROOT / "external/ibreader"
LIBWEREAD = ROOT / "external/libweread/libweread"
WEREAD_APP = ROOT / "external/weread-app"


def write_esp_stubs(stub_dir: Path) -> None:
    (stub_dir / "freertos").mkdir(parents=True, exist_ok=True)
    (stub_dir / "lvgl.h").write_text(
        """#pragma once
#include <stdint.h>
#include <stddef.h>
#define LV_IMAGE_HEADER_MAGIC 0x19u
#define LV_IMAGE_FLAGS_USER5  0x2000u
typedef enum {
    LV_COLOR_FORMAT_I1 = 0x07,
    LV_COLOR_FORMAT_L8 = 0x06,
    LV_COLOR_FORMAT_A8 = 0x0E,
} lv_color_format_t;
typedef struct {
    uint32_t magic : 8;
    uint32_t cf : 8;
    uint32_t flags : 16;
    uint32_t w : 16;
    uint32_t h : 16;
    uint32_t stride : 16;
    uint32_t reserved_2 : 16;
} lv_image_header_t;
typedef struct {
    lv_image_header_t header;
    uint32_t data_size;
    const uint8_t *data;
    const void *reserved;
    const void *reserved_2;
} lv_image_dsc_t;
""",
        encoding="utf-8",
    )
    (stub_dir / "esp_heap_caps.h").write_text(
        """#pragma once
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
#define MALLOC_CAP_SPIRAM   (1u << 10)
#define MALLOC_CAP_INTERNAL (1u << 11)
#define MALLOC_CAP_8BIT     (1u << 2)
#define MALLOC_CAP_DMA      (1u << 3)
void  *heap_caps_malloc(size_t size, uint32_t caps);
void   heap_caps_free(void *ptr);
size_t heap_caps_get_free_size(uint32_t caps);
size_t heap_caps_get_largest_free_block(uint32_t caps);
size_t heap_caps_get_minimum_free_size(uint32_t caps);
#ifdef __cplusplus
}
#endif
""",
        encoding="utf-8",
    )
    (stub_dir / "esp_log.h").write_text(
        """#pragma once
#define ESP_LOGE(tag, fmt, ...) ((void)(tag))
#define ESP_LOGW(tag, fmt, ...) ((void)(tag))
#define ESP_LOGI(tag, fmt, ...) ((void)(tag))
#define ESP_LOGD(tag, fmt, ...) ((void)(tag))
""",
        encoding="utf-8",
    )
    (stub_dir / "esp_timer.h").write_text(
        """#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
int64_t esp_timer_get_time(void);
#ifdef __cplusplus
}
#endif
""",
        encoding="utf-8",
    )
    (stub_dir / "freertos/FreeRTOS.h").write_text(
        """#pragma once
#include <stdint.h>
typedef int BaseType_t;
typedef unsigned int UBaseType_t;
typedef uint32_t TickType_t;
typedef uint8_t StackType_t;
#define pdTRUE 1
#define pdFALSE 0
#define pdPASS 1
#define pdFAIL 0
#define tskIDLE_PRIORITY 0u
#define tskNO_AFFINITY (-1)
#define portMAX_DELAY 0xFFFFFFFFu
#define pdMS_TO_TICKS(ms) ((TickType_t)(ms))
""",
        encoding="utf-8",
    )
    (stub_dir / "freertos/task.h").write_text(
        """#pragma once
#include "freertos/FreeRTOS.h"
#ifdef __cplusplus
extern "C" {
#endif
typedef void *TaskHandle_t;
typedef void (*TaskFunction_t)(void *);
TaskHandle_t xTaskGetCurrentTaskHandle(void);
UBaseType_t  uxTaskGetStackHighWaterMark(TaskHandle_t task);
void         vTaskDelete(TaskHandle_t task);
void         vTaskDeleteWithCaps(TaskHandle_t task);
#ifdef __cplusplus
}
#endif
""",
        encoding="utf-8",
    )
    (stub_dir / "freertos/semphr.h").write_text(
        """#pragma once
#include "freertos/FreeRTOS.h"
#ifdef __cplusplus
extern "C" {
#endif
typedef void *SemaphoreHandle_t;
SemaphoreHandle_t xSemaphoreCreateMutex(void);
SemaphoreHandle_t xSemaphoreCreateBinary(void);
BaseType_t        xSemaphoreTake(SemaphoreHandle_t sem, TickType_t ticks);
BaseType_t        xSemaphoreGive(SemaphoreHandle_t sem);
void              vSemaphoreDelete(SemaphoreHandle_t sem);
#ifdef __cplusplus
}
#endif
""",
        encoding="utf-8",
    )


def main() -> None:
    cc = os.environ.get("CC", "cc")
    cxx = os.environ.get("CXX", "c++")
    san_flags = ["-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-g", "-O1"]
    warn_flags = ["-Wall", "-Wextra", "-Werror"]

    with tempfile.TemporaryDirectory(prefix="eink-pal-integ-") as tmp_str:
        tmp = Path(tmp_str)
        stubs = tmp / "stubs"
        write_esp_stubs(stubs)

        inc_flags = [
            f"-I{stubs}",
            f"-I{ROOT / 'main'}",
            f"-I{INKBOOK / 'libs/ikb/include'}",
            f"-I{IBREADER / 'libs/reader/include'}",
            f"-I{IBREADER / 'libs/pal/include'}",
            f"-I{IBREADER / 'libs/core/include'}",
            f"-I{IBREADER / 'libs/ui/include'}",
            f"-I{IBREADER / 'apps/reader'}",
            f"-isystem{IBREADER / 'third_party'}",
            f"-I{LIBWEREAD / 'include'}",
            f"-I{LIBWEREAD / 'src'}",
            f"-I{LIBWEREAD / 'src/core'}",
            f"-I{WEREAD_APP / 'include'}",
            "-DWR_WITH_IKB=1",
        ]

        c_sources = (
            sorted((INKBOOK / "libs/ikb/src").glob("*.c"))
            + sorted((IBREADER / "libs/reader/src").glob("*.c"))
            + sorted((IBREADER / "libs/core/src").glob("*.c"))
            + sorted((IBREADER / "libs/ui/src").glob("*.c"))
            + [IBREADER / "apps/reader/font_builtin.c"]
            + sorted((LIBWEREAD / "src").rglob("*.c"))
            + [
                WEREAD_APP / "src/rd_source_weread.c",
                WEREAD_APP / "src/weread_provider.c",
            ]
        )

        obj_files = []
        for idx, src in enumerate(c_sources):
            obj = tmp / f"c_{idx}_{src.stem}.o"
            subprocess.run(
                [cc, "-std=gnu11", *san_flags, *warn_flags, *inc_flags, "-c", str(src), "-o", str(obj)],
                cwd=tmp,
                check=True,
            )
            obj_files.append(obj)

        cxx_sources = [
            ROOT / "main/infra/inkbook/ibr_pal_mem_esp32.cc",
            ROOT / "main/infra/inkbook/ibr_pal_fs_esp32.cc",
            ROOT / "main/infra/inkbook/ibr_pal_task_esp32.cc",
            ROOT / "main/infra/inkbook/ibr_pal_image_esp32.cc",
            Path(__file__).with_suffix(".cc").resolve(),
        ]
        for idx, src in enumerate(cxx_sources):
            obj = tmp / f"cxx_{idx}_{src.stem}.o"
            subprocess.run(
                [cxx, "-std=c++17", *san_flags, *warn_flags, *inc_flags, "-c", str(src), "-o", str(obj)],
                cwd=tmp,
                check=True,
            )
            obj_files.append(obj)

        exe = tmp / "test_eink_pal_integration"
        subprocess.run(
            [cxx, "-std=c++17", *san_flags, *[str(o) for o in obj_files], "-lz", "-lpthread", "-lm", "-o", str(exe)],
            cwd=tmp,
            check=True,
        )
        subprocess.run([str(exe)], cwd=tmp, check=True)


if __name__ == "__main__":
    main()
