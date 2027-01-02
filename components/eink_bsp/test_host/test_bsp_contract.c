#include "bsp_display.h"
#include "bsp_audio.h"
#include "bsp_frontlight.h"
#include "bsp_input.h"
#include "bsp_power.h"
#include "bsp_profile.h"
#include "bsp_storage.h"
#include "bsp_types.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef ESP_PLATFORM
#error "Host contract test must compile without ESP_PLATFORM"
#endif

static int s_failures = 0;

static void check_cond(int cond, const char *expr, int line) {
    if (!cond) {
        fprintf(stderr, "FAIL [line %d]: %s\n", line, expr);
        s_failures++;
    }
}

#define CHECK(expr) check_cond((expr) ? 1 : 0, #expr, __LINE__)

static void test_contract_types_and_enums(void) {
    CHECK(EINK_BSP_CONTRACT_MAJOR == 1u);
    CHECK(EINK_BSP_CONTRACT_MINOR == 0u);
    CHECK(BSP_OK == 0);
    CHECK(BSP_ERR_FAIL < 0);
    CHECK(BSP_ERR_INVALID_ARG < 0);
    CHECK(BSP_ERR_INVALID_STATE < 0);
    CHECK(BSP_ERR_NOT_SUPPORTED < 0);
    CHECK(BSP_ERR_NOT_FOUND < 0);
    CHECK(BSP_ERR_NO_MEM < 0);
    CHECK(BSP_ERR_TIMEOUT < 0);
    CHECK(BSP_ERR_BUSY < 0);
    CHECK(BSP_ERR_IO < 0);
    CHECK(BSP_ERR_ABORTED < 0);

    CHECK((BSP_PIXFMT_I1 & BSP_PIXFMT_I4) == 0u);
    CHECK((BSP_PIXFMT_I1 & BSP_PIXFMT_L8) == 0u);
    CHECK((BSP_PIXFMT_I4 & BSP_PIXFMT_L8) == 0u);
    CHECK(BSP_KEY_MAX == 12);
    CHECK(BSP_MAX_CHARGE_CURRENTS == 4u);

    /* Ensure key public contract structs instantiate cleanly in pure C11. */
    bsp_display_caps_t disp_caps;
    memset(&disp_caps, 0, sizeof(disp_caps));
    disp_caps.native_format = BSP_PIXFMT_I1;
    disp_caps.supported_formats = BSP_PIXFMT_I1 | BSP_PIXFMT_L8;
    CHECK(disp_caps.native_format == BSP_PIXFMT_I1);

    bsp_frame_view_t view = {
        .pixels = NULL,
        .width = 480u,
        .height = 800u,
        .stride_bytes = 60u,
        .format = BSP_PIXFMT_I1
    };
    CHECK(view.stride_bytes >= (uint16_t)((view.width + 7u) / 8u));

    bsp_input_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = BSP_INPUT_EVENT_KEY;
    ev.u.key.key = BSP_KEY_POWER;
    ev.u.key.pressed = true;
    CHECK(ev.u.key.key == BSP_KEY_POWER && ev.u.key.pressed);

    bsp_battery_info_t bat;
    memset(&bat, 0, sizeof(bat));
    bat.charge_state = BSP_CHARGE_UNKNOWN;
    CHECK(!bat.valid && bat.charge_state == BSP_CHARGE_UNKNOWN);

    bsp_storage_mount_cfg_t mcfg = {
        .mount_point = "/sdcard",
        .max_open_files = 8u,
        .format_if_failed = false
    };
    CHECK(strcmp(mcfg.mount_point, "/sdcard") == 0 && !mcfg.format_if_failed);
}

static void test_weak_defaults(void) {
    CHECK(bsp_board_init() == BSP_OK);
    CHECK(bsp_board_init() == BSP_OK); /* idempotent */

    CHECK(bsp_bus_quiesce_for_flash(true) == BSP_OK);
    CHECK(bsp_bus_quiesce_for_flash(false) == BSP_OK);

    CHECK(bsp_display_get() == NULL);
    CHECK(bsp_input_get() == NULL);
    CHECK(bsp_power_get() == NULL);
    CHECK(bsp_frontlight_get() == NULL);
    CHECK(bsp_storage_get() == NULL);
}

static void test_generic_profile_invariants(const bsp_board_profile_t *p) {
    CHECK(p != NULL);
    if (p == NULL) {
        return;
    }

    CHECK(p->contract_major == EINK_BSP_CONTRACT_MAJOR);
    CHECK(p->contract_minor == EINK_BSP_CONTRACT_MINOR);
    CHECK(p->board_id != NULL && p->board_id[0] != '\0');
    CHECK(p->display_name != NULL && p->display_name[0] != '\0');

#ifdef EXPECTED_BOARD_ID
    CHECK(strcmp(p->board_id, EXPECTED_BOARD_ID) == 0);
#endif

    /* Valid panel geometry: known E-Ink portrait dimensions and legal rotation. */
    const bool known_panel =
        (p->panel.width == 684u && p->panel.height == 1216u) ||
        (p->panel.width == 480u && p->panel.height == 800u);
    CHECK(known_panel);
    CHECK(p->panel.default_rotation_deg == 0u ||
          p->panel.default_rotation_deg == 90u ||
          p->panel.default_rotation_deg == 180u ||
          p->panel.default_rotation_deg == 270u);
    CHECK((uint32_t)p->panel.insets.left + (uint32_t)p->panel.insets.right < p->panel.width);
    CHECK((uint32_t)p->panel.insets.top + (uint32_t)p->panel.insets.bottom < p->panel.height);
    CHECK(p->panel.ui_scale_pct >= 50u && p->panel.ui_scale_pct <= 400u);

    /* Key mask must be non-empty and restricted to valid BSP_KEY_* bits. */
    const uint32_t all_valid_keys = (1u << BSP_KEY_MAX) - 1u;
    CHECK(p->key_mask != 0u);
    CHECK((p->key_mask & ~all_valid_keys) == 0u);

    /* CPU frequency ordering and physical hint bounds. */
    CHECK(p->hints.cpu_min_mhz > 0u);
    CHECK(p->hints.cpu_min_mhz <= p->hints.cpu_idle_mhz);
    CHECK(p->hints.cpu_idle_mhz <= p->hints.cpu_active_mhz);
    CHECK(p->hints.cpu_active_mhz <= p->hints.cpu_max_mhz);
    CHECK(p->hints.frontlight_max_duty_pct <= 100u);
    CHECK(p->hints.battery_step_pct >= 1u && p->hints.battery_step_pct <= 25u);

    /* Battery voltage threshold invariants. */
    if (p->hints.battery_full_mv > 0u && p->hints.battery_full_exit_mv > 0u) {
        CHECK(p->hints.battery_full_exit_mv < p->hints.battery_full_mv);
    }
    if (p->hints.battery_full_mv == 0u) {
        CHECK(p->hints.battery_full_exit_mv == 0u);
    }

    /* Charge current invariants. */
    CHECK(p->hints.charge_current_count <= BSP_MAX_CHARGE_CURRENTS);
    if (p->hints.charge_current_count > 0u) {
        bool default_found = false;
        uint16_t prev_ma = 0u;
        for (uint8_t i = 0u; i < p->hints.charge_current_count; ++i) {
            const uint16_t cur_ma = p->hints.charge_current_options_ma[i];
            CHECK(cur_ma > 0u);
            CHECK(cur_ma > prev_ma);
            prev_ma = cur_ma;
            if (cur_ma == p->hints.charge_current_default_ma) {
                default_found = true;
            }
        }
        CHECK(default_found);
        for (uint8_t i = p->hints.charge_current_count; i < BSP_MAX_CHARGE_CURRENTS; ++i) {
            CHECK(p->hints.charge_current_options_ma[i] == 0u);
        }
    } else {
        CHECK(p->hints.charge_current_default_ma == 0u);
        for (uint8_t i = 0u; i < BSP_MAX_CHARGE_CURRENTS; ++i) {
            CHECK(p->hints.charge_current_options_ma[i] == 0u);
        }
    }

    /* Capability hierarchy consistency. */
    if (bsp_has_cap(BSP_CAP_FRONTLIGHT_WARM)) {
        CHECK(bsp_has_cap(BSP_CAP_FRONTLIGHT));
    }
    if (bsp_has_cap(BSP_CAP_TOUCH_COVER_KEYS)) {
        CHECK(bsp_has_cap(BSP_CAP_TOUCH));
    }
    if (bsp_has_cap(BSP_CAP_USB_MSC_SHARES_CONSOLE)) {
        CHECK(bsp_has_cap(BSP_CAP_USB_MSC));
    }
    if (bsp_has_cap(BSP_CAP_FRONTLIGHT)) {
        CHECK(p->hints.frontlight_max_duty_pct > 0u);
    } else {
        CHECK(p->hints.frontlight_max_duty_pct == 0u);
    }

    /* bsp_has_cap() must match every bit of profile->caps exactly. */
    for (uint32_t bit = 0u; bit < 16u; ++bit) {
        const bsp_cap_flags_t flag = (bsp_cap_flags_t)(1u << bit);
        const bool expected = (p->caps & (uint32_t)flag) != 0u;
        CHECK(bsp_has_cap(flag) == expected);
    }
    CHECK(!bsp_has_cap(BSP_CAP_NONE));
}

static void test_board_specific_capabilities(const bsp_board_profile_t *p) {
    if (p == NULL || p->board_id == NULL) {
        return;
    }

    if (strcmp(p->board_id, "metalio-eink4-plus") == 0) {
        CHECK(p->panel.width == 684u && p->panel.height == 1216u);
        CHECK(bsp_has_cap(BSP_CAP_FRONTLIGHT));
        CHECK(bsp_has_cap(BSP_CAP_FRONTLIGHT_WARM));
        CHECK(bsp_has_cap(BSP_CAP_VCOM_CALIB));
        CHECK(bsp_has_cap(BSP_CAP_TOUCH));
        CHECK(bsp_has_cap(BSP_CAP_TOUCH_COVER_KEYS));
        CHECK(bsp_has_cap(BSP_CAP_SD_CARD));
        CHECK(bsp_has_cap(BSP_CAP_USB_MSC));
        CHECK(!bsp_has_cap(BSP_CAP_USB_MSC_SHARES_CONSOLE));
        CHECK(bsp_has_cap(BSP_CAP_BATTERY_GAUGE));
        CHECK(bsp_has_cap(BSP_CAP_CHARGER_IC));
        CHECK(bsp_has_cap(BSP_CAP_HW_POWER_OFF));
        CHECK(bsp_has_cap(BSP_CAP_DISPLAY_PAGE_WIPE));
        CHECK(bsp_has_cap(BSP_CAP_SPEAKER));
    } else if (strcmp(p->board_id, "metalio-eink4") == 0) {
        CHECK(p->panel.width == 480u && p->panel.height == 800u);
        CHECK(bsp_has_cap(BSP_CAP_TOUCH));
        CHECK(bsp_has_cap(BSP_CAP_TOUCH_COVER_KEYS));
        CHECK(bsp_has_cap(BSP_CAP_BATTERY_GAUGE));
        CHECK(bsp_has_cap(BSP_CAP_CHARGER_IC));
        CHECK(bsp_has_cap(BSP_CAP_SD_CARD));
        CHECK(bsp_has_cap(BSP_CAP_USB_MSC));
        CHECK(bsp_has_cap(BSP_CAP_USB_MSC_SHARES_CONSOLE));
        CHECK(bsp_has_cap(BSP_CAP_HW_POWER_OFF));
        CHECK(!bsp_has_cap(BSP_CAP_FRONTLIGHT));
        CHECK(!bsp_has_cap(BSP_CAP_FRONTLIGHT_WARM));
        CHECK(!bsp_has_cap(BSP_CAP_VCOM_CALIB));
        CHECK(!bsp_has_cap(BSP_CAP_DISPLAY_PAGE_WIPE));
        CHECK(!bsp_has_cap(BSP_CAP_SPEAKER));
    } else if (strcmp(p->board_id, "metalio-eink4-lite") == 0) {
        CHECK(p->panel.width == 480u && p->panel.height == 800u);
        CHECK(bsp_has_cap(BSP_CAP_TOUCH));
        CHECK(bsp_has_cap(BSP_CAP_TOUCH_COVER_KEYS));
        CHECK(bsp_has_cap(BSP_CAP_SD_CARD));
        CHECK(bsp_has_cap(BSP_CAP_USB_MSC));
        CHECK(bsp_has_cap(BSP_CAP_USB_MSC_SHARES_CONSOLE));
        CHECK(bsp_has_cap(BSP_CAP_HW_POWER_OFF));
        CHECK(!bsp_has_cap(BSP_CAP_FRONTLIGHT));
        CHECK(!bsp_has_cap(BSP_CAP_FRONTLIGHT_WARM));
        CHECK(!bsp_has_cap(BSP_CAP_VCOM_CALIB));
        CHECK(!bsp_has_cap(BSP_CAP_BATTERY_GAUGE));
        CHECK(!bsp_has_cap(BSP_CAP_CHARGER_IC));
    } else if (strcmp(p->board_id, "generic-s3-spi-epd") == 0) {
        CHECK(p->panel.width == 480u && p->panel.height == 800u);
        CHECK(p->caps == (uint32_t)BSP_CAP_SD_CARD);
        CHECK(bsp_has_cap(BSP_CAP_SD_CARD));
        CHECK(!bsp_has_cap(BSP_CAP_TOUCH));
        CHECK(!bsp_has_cap(BSP_CAP_FRONTLIGHT));
        CHECK(!bsp_has_cap(BSP_CAP_VCOM_CALIB));
        CHECK(!bsp_has_cap(BSP_CAP_USB_MSC));
        CHECK(!bsp_has_cap(BSP_CAP_BATTERY_GAUGE));
        CHECK(!bsp_has_cap(BSP_CAP_CHARGER_IC));
        CHECK(!bsp_has_cap(BSP_CAP_HW_POWER_OFF));
        CHECK((p->key_mask & (1u << BSP_KEY_BOOT)) != 0u);
        CHECK((p->key_mask & (1u << BSP_KEY_PAGE_PREV)) != 0u);
        CHECK((p->key_mask & (1u << BSP_KEY_PAGE_NEXT)) != 0u);
        CHECK((p->key_mask & (1u << BSP_KEY_BACK)) != 0u);
        CHECK((p->key_mask & (1u << BSP_KEY_CONFIRM)) != 0u);
        CHECK((p->key_mask & (1u << BSP_KEY_COVER_HOME)) == 0u);
    }
}

int main(void) {
    const bsp_board_profile_t *profile = bsp_board_get_profile();

    test_contract_types_and_enums();
    test_weak_defaults();
    test_generic_profile_invariants(profile);
    test_board_specific_capabilities(profile);

    if (s_failures != 0) {
        fprintf(stderr, "eink_bsp host contract test FAILED (%d failure(s)) for board '%s'\n",
                s_failures, (profile != NULL && profile->board_id != NULL) ? profile->board_id : "<null>");
        return EXIT_FAILURE;
    }

    printf("PASS  board=%-20s panel=%ux%u rot=%u caps=0x%04x keys=0x%03x\n",
           profile->board_id,
           (unsigned)profile->panel.width,
           (unsigned)profile->panel.height,
           (unsigned)profile->panel.default_rotation_deg,
           (unsigned)profile->caps,
           (unsigned)profile->key_mask);
    return EXIT_SUCCESS;
}
