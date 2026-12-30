#include "infra/inkbook/ibr_pal_task_esp32.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <new>

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#ifdef ESP_PLATFORM
#include <freertos/idf_additions.h>
#endif
#include <freertos/semphr.h>
#include <freertos/task.h>

#include "infra/tasks/task_create.h"

namespace {

constexpr uint32_t kDefaultIoStackBytes = 16u * 1024u;
constexpr uint32_t kDefaultPrerenderStackBytes = 12u * 1024u;
/* `ibr_io` performs WeRead auth/NVS Flash writes while CONFIG_SPI_FLASH_AUTO_SUSPEND is off,
 * so its stack MUST reside in internal SRAM (stack_caps = 0, exit via vTaskDelete).
 * `ibr_pre` only reads SD/PSRAM and never writes Flash/NVS, so its stack lives in PSRAM. */
constexpr uint32_t kIoStackCaps = 0u;
constexpr uint32_t kPrerenderStackCaps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;

struct TaskNode {
    ibr_job_fn fn = nullptr;
    void      *arg = nullptr;
    TaskNode  *next = nullptr;
};

void *TaskNodeAlloc() {
    void *p = heap_caps_malloc(sizeof(TaskNode), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (p == nullptr) {
        p = heap_caps_malloc(sizeof(TaskNode), MALLOC_CAP_8BIT);
    }
    return p;
}

void TaskNodeFree(TaskNode *node) {
    heap_caps_free(node);
}

void UpdateMinAtomic(std::atomic<uint32_t> &target, uint32_t candidate) {
    uint32_t cur = target.load(std::memory_order_relaxed);
    while (candidate < cur &&
           !target.compare_exchange_weak(cur, candidate, std::memory_order_relaxed)) {
    }
}

}  // namespace

struct ibr_pal_task_esp32_s {
    SemaphoreHandle_t     lock = nullptr;
    SemaphoreHandle_t     io_sem = nullptr;
    SemaphoreHandle_t     pre_sem = nullptr;
    SemaphoreHandle_t     idle_sem = nullptr;
    SemaphoreHandle_t     io_exit_sem = nullptr;
    SemaphoreHandle_t     pre_exit_sem = nullptr;

    TaskHandle_t          io_task = nullptr;
    TaskHandle_t          pre_task = nullptr;
    bool                  io_started = false;
    bool                  pre_started = false;
    bool                  shutting_down = false;
    bool                  manual_io_mode = false;

    TaskNode             *io_head = nullptr;
    TaskNode             *io_tail = nullptr;
    size_t                io_queued = 0u;
    size_t                io_running = 0u;

    TaskNode             *pre_head = nullptr;
    TaskNode             *pre_tail = nullptr;
    size_t                pre_queued = 0u;
    size_t                pre_running = 0u;

    std::atomic<uint32_t> min_io_stack_free{UINT32_MAX};
    std::atomic<uint32_t> min_pre_stack_free{UINT32_MAX};
};

namespace {

void SampleStackHeadroom(std::atomic<uint32_t> &slot) {
    const uint32_t bytes =
        static_cast<uint32_t>(uxTaskGetStackHighWaterMark(nullptr)) * static_cast<uint32_t>(sizeof(StackType_t));
    UpdateMinAtomic(slot, bytes);
}

void IoWorkerTask(void *arg) {
    auto *p = static_cast<ibr_pal_task_esp32_t *>(arg);
    SampleStackHeadroom(p->min_io_stack_free);

    for (;;) {
        xSemaphoreTake(p->lock, portMAX_DELAY);
        if (p->shutting_down && (p->manual_io_mode || p->io_head == nullptr)) {
            xSemaphoreGive(p->lock);
            break;
        }
        if (p->manual_io_mode || p->io_head == nullptr) {
            xSemaphoreGive(p->lock);
            xSemaphoreTake(p->io_sem, portMAX_DELAY);
            continue;
        }

        TaskNode *node = p->io_head;
        p->io_head = node->next;
        if (p->io_head == nullptr) {
            p->io_tail = nullptr;
        }
        p->io_queued--;
        p->io_running++;
        xSemaphoreGive(p->lock);

        node->fn(node->arg);
        TaskNodeFree(node);
        SampleStackHeadroom(p->min_io_stack_free);

        xSemaphoreTake(p->lock, portMAX_DELAY);
        p->io_running--;
        const bool idle_now = (p->io_running == 0u && (p->manual_io_mode || p->io_queued == 0u));
        xSemaphoreGive(p->lock);
        if (idle_now) {
            xSemaphoreGive(p->idle_sem);
        }
    }

    xSemaphoreGive(p->io_exit_sem);
    vTaskDelete(nullptr);
}

void PrerenderWorkerTask(void *arg) {
    auto *p = static_cast<ibr_pal_task_esp32_t *>(arg);
    SampleStackHeadroom(p->min_pre_stack_free);

    for (;;) {
        xSemaphoreTake(p->lock, portMAX_DELAY);
        if (p->shutting_down && p->pre_head == nullptr) {
            xSemaphoreGive(p->lock);
            break;
        }
        if (p->pre_head == nullptr) {
            xSemaphoreGive(p->lock);
            xSemaphoreTake(p->pre_sem, portMAX_DELAY);
            continue;
        }

        TaskNode *node = p->pre_head;
        p->pre_head = node->next;
        if (p->pre_head == nullptr) {
            p->pre_tail = nullptr;
        }
        p->pre_queued--;
        p->pre_running++;
        xSemaphoreGive(p->lock);

        node->fn(node->arg);
        TaskNodeFree(node);
        SampleStackHeadroom(p->min_pre_stack_free);

        xSemaphoreTake(p->lock, portMAX_DELAY);
        p->pre_running--;
        const bool pre_idle_now = (p->pre_queued == 0u && p->pre_running == 0u);
        xSemaphoreGive(p->lock);
        if (pre_idle_now) {
            xSemaphoreGive(p->idle_sem);
        }
    }

    xSemaphoreGive(p->pre_exit_sem);
    vTaskDeleteWithCaps(nullptr);
}

ikb_err_t PalSubmitIo(void *ctx, ibr_job_fn fn, void *arg) {
    auto *p = static_cast<ibr_pal_task_esp32_t *>(ctx);
    if (p == nullptr || fn == nullptr) {
        return IKB_ERR_INVALID_ARG;
    }
    auto *node = static_cast<TaskNode *>(TaskNodeAlloc());
    if (node == nullptr) {
        return IKB_ERR_NOMEM;
    }
    node->fn   = fn;
    node->arg  = arg;
    node->next = nullptr;

    xSemaphoreTake(p->lock, portMAX_DELAY);
    if (p->shutting_down) {
        xSemaphoreGive(p->lock);
        TaskNodeFree(node);
        return IKB_ERR_ABORTED;
    }
    if (p->io_tail != nullptr) {
        p->io_tail->next = node;
    } else {
        p->io_head = node;
    }
    p->io_tail = node;
    p->io_queued++;
    const bool kick = !p->manual_io_mode;
    xSemaphoreGive(p->lock);

    if (kick) {
        xSemaphoreGive(p->io_sem);
    }
    return IKB_OK;
}

ikb_err_t PalSubmitPrerender(void *ctx, ibr_job_fn fn, void *arg) {
    auto *p = static_cast<ibr_pal_task_esp32_t *>(ctx);
    if (p == nullptr || fn == nullptr) {
        return IKB_ERR_INVALID_ARG;
    }
    auto *node = static_cast<TaskNode *>(TaskNodeAlloc());
    if (node == nullptr) {
        return IKB_ERR_NOMEM;
    }
    node->fn   = fn;
    node->arg  = arg;
    node->next = nullptr;

    xSemaphoreTake(p->lock, portMAX_DELAY);
    if (p->shutting_down) {
        xSemaphoreGive(p->lock);
        TaskNodeFree(node);
        return IKB_ERR_ABORTED;
    }
    if (p->pre_tail != nullptr) {
        p->pre_tail->next = node;
    } else {
        p->pre_head = node;
    }
    p->pre_tail = node;
    p->pre_queued++;
    xSemaphoreGive(p->lock);

    xSemaphoreGive(p->pre_sem);
    return IKB_OK;
}

void PalWaitPrerender(void *ctx) {
    auto *p = static_cast<ibr_pal_task_esp32_t *>(ctx);
    if (p == nullptr) {
        return;
    }
    const TaskHandle_t self = xTaskGetCurrentTaskHandle();
    if (p->pre_started && self == p->pre_task) {
        return;
    }
    for (;;) {
        xSemaphoreTake(p->lock, portMAX_DELAY);
        const bool busy = (p->pre_queued > 0u || p->pre_running > 0u);
        xSemaphoreGive(p->lock);
        if (!busy) {
            break;
        }
        xSemaphoreTake(p->idle_sem, pdMS_TO_TICKS(20));
    }
}

void PalWaitIdle(void *ctx) {
    auto *p = static_cast<ibr_pal_task_esp32_t *>(ctx);
    if (p == nullptr) {
        return;
    }
    const TaskHandle_t self = xTaskGetCurrentTaskHandle();
    const bool on_io = p->io_started && (self == p->io_task);
    const bool on_pre = p->pre_started && (self == p->pre_task);

    for (;;) {
        xSemaphoreTake(p->lock, portMAX_DELAY);
        const bool pre_busy = !on_pre && (p->pre_queued > 0u || p->pre_running > 0u);
        const bool io_busy = !on_io && (p->io_running > 0u || (!p->manual_io_mode && p->io_queued > 0u));
        xSemaphoreGive(p->lock);
        if (!pre_busy && !io_busy) {
            break;
        }
        xSemaphoreTake(p->idle_sem, pdMS_TO_TICKS(20));
    }
}

uint64_t PalClockUs(void * /*ctx*/) {
    const int64_t t = esp_timer_get_time();
    return (t > 0) ? static_cast<uint64_t>(t) : 0ull;
}

}  // namespace

void ibr_pal_task_esp32_cfg_default(ibr_pal_task_esp32_cfg_t *out_cfg) {
    if (out_cfg == nullptr) {
        return;
    }
    std::memset(out_cfg, 0, sizeof(*out_cfg));
    out_cfg->io_stack_bytes        = kDefaultIoStackBytes;
    out_cfg->prerender_stack_bytes = kDefaultPrerenderStackBytes;
    out_cfg->io_priority           = static_cast<uint8_t>(tskIDLE_PRIORITY + 2);
    out_cfg->prerender_priority    = static_cast<uint8_t>(tskIDLE_PRIORITY + 1);
    out_cfg->manual_io_mode        = false;
}

ikb_err_t ibr_pal_task_esp32_create(ibr_pal_task_esp32_t **out_task,
                                    const ibr_pal_task_esp32_cfg_t *cfg) {
    if (out_task == nullptr) {
        return IKB_ERR_INVALID_ARG;
    }
    *out_task = nullptr;

    ibr_pal_task_esp32_cfg_t eff{};
    if (cfg != nullptr) {
        eff = *cfg;
        if (eff.io_stack_bytes == 0u) {
            eff.io_stack_bytes = kDefaultIoStackBytes;
        }
        if (eff.prerender_stack_bytes == 0u) {
            eff.prerender_stack_bytes = kDefaultPrerenderStackBytes;
        }
        if (eff.io_priority == 0u) {
            eff.io_priority = static_cast<uint8_t>(tskIDLE_PRIORITY + 2);
        }
        if (eff.prerender_priority == 0u) {
            eff.prerender_priority = static_cast<uint8_t>(tskIDLE_PRIORITY + 1);
        }
    } else {
        ibr_pal_task_esp32_cfg_default(&eff);
    }

    void *raw = heap_caps_malloc(sizeof(ibr_pal_task_esp32_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (raw == nullptr) {
        raw = heap_caps_malloc(sizeof(ibr_pal_task_esp32_t), MALLOC_CAP_8BIT);
    }
    if (raw == nullptr) {
        return IKB_ERR_NOMEM;
    }
    auto *p = new (raw) ibr_pal_task_esp32_t();
    p->manual_io_mode = eff.manual_io_mode;
    p->min_io_stack_free.store(eff.io_stack_bytes, std::memory_order_relaxed);
    p->min_pre_stack_free.store(eff.prerender_stack_bytes, std::memory_order_relaxed);

    p->lock         = xSemaphoreCreateMutex();
    p->io_sem       = xSemaphoreCreateBinary();
    p->pre_sem      = xSemaphoreCreateBinary();
    p->idle_sem     = xSemaphoreCreateBinary();
    p->io_exit_sem  = xSemaphoreCreateBinary();
    p->pre_exit_sem = xSemaphoreCreateBinary();
    if (!p->lock || !p->io_sem || !p->pre_sem || !p->idle_sem || !p->io_exit_sem || !p->pre_exit_sem) {
        ibr_pal_task_esp32_destroy(p);
        return IKB_ERR_NOMEM;
    }

    if (FirmwareCreateTask(IoWorkerTask, "ibr_io", eff.io_stack_bytes, p,
                           eff.io_priority, &p->io_task, tskNO_AFFINITY, kIoStackCaps) != pdPASS) {
        ibr_pal_task_esp32_destroy(p);
        return IKB_ERR_NOMEM;
    }
    p->io_started = true;

    if (FirmwareCreateTask(PrerenderWorkerTask, "ibr_pre", eff.prerender_stack_bytes, p,
                           eff.prerender_priority, &p->pre_task, tskNO_AFFINITY, kPrerenderStackCaps) != pdPASS) {
        ibr_pal_task_esp32_destroy(p);
        return IKB_ERR_NOMEM;
    }
    p->pre_started = true;

    *out_task = p;
    return IKB_OK;
}

void ibr_pal_task_esp32_destroy(ibr_pal_task_esp32_t *task) {
    if (task == nullptr) {
        return;
    }

    if (task->lock != nullptr) {
        xSemaphoreTake(task->lock, portMAX_DELAY);
        task->manual_io_mode = false;
        xSemaphoreGive(task->lock);
        if (task->io_started) {
            xSemaphoreGive(task->io_sem);
        }
        if (task->pre_started) {
            xSemaphoreGive(task->pre_sem);
        }
        PalWaitIdle(task);

        xSemaphoreTake(task->lock, portMAX_DELAY);
        task->shutting_down = true;
        xSemaphoreGive(task->lock);

        if (task->io_started) {
            xSemaphoreGive(task->io_sem);
            xSemaphoreTake(task->io_exit_sem, portMAX_DELAY);
            task->io_started = false;
            task->io_task = nullptr;
        }
        if (task->pre_started) {
            xSemaphoreGive(task->pre_sem);
            xSemaphoreTake(task->pre_exit_sem, portMAX_DELAY);
            task->pre_started = false;
            task->pre_task = nullptr;
        }

        while (task->io_head != nullptr) {
            TaskNode *nxt = task->io_head->next;
            TaskNodeFree(task->io_head);
            task->io_head = nxt;
        }
        task->io_tail = nullptr;
        while (task->pre_head != nullptr) {
            TaskNode *nxt = task->pre_head->next;
            TaskNodeFree(task->pre_head);
            task->pre_head = nxt;
        }
        task->pre_tail = nullptr;
    }

    if (task->pre_exit_sem) vSemaphoreDelete(task->pre_exit_sem);
    if (task->io_exit_sem)  vSemaphoreDelete(task->io_exit_sem);
    if (task->idle_sem)     vSemaphoreDelete(task->idle_sem);
    if (task->pre_sem)      vSemaphoreDelete(task->pre_sem);
    if (task->io_sem)       vSemaphoreDelete(task->io_sem);
    if (task->lock)         vSemaphoreDelete(task->lock);

    task->~ibr_pal_task_esp32_s();
    heap_caps_free(task);
}

void ibr_pal_task_esp32_bind(ibr_pal_task_esp32_t *task, ibr_pal_t *inout_pal) {
    if (task == nullptr || inout_pal == nullptr) {
        return;
    }
    inout_pal->task.submit_io        = PalSubmitIo;
    inout_pal->task.submit_prerender = PalSubmitPrerender;
    inout_pal->task.wait_prerender   = PalWaitPrerender;
    inout_pal->task.wait_idle        = PalWaitIdle;
    inout_pal->task.clock_us         = PalClockUs;
    inout_pal->task.ctx              = task;
}

uint32_t ibr_pal_task_esp32_min_stack_free(const ibr_pal_task_esp32_t *task) {
    if (task == nullptr) {
        return 0u;
    }
    const uint32_t a = task->min_io_stack_free.load(std::memory_order_relaxed);
    const uint32_t b = task->min_pre_stack_free.load(std::memory_order_relaxed);
    return std::min(a, b);
}

void ibr_pal_task_esp32_set_manual_io(ibr_pal_task_esp32_t *task, bool manual_mode) {
    if (task == nullptr || task->lock == nullptr) {
        return;
    }
    xSemaphoreTake(task->lock, portMAX_DELAY);
    task->manual_io_mode = manual_mode;
    const bool kick = !manual_mode && (task->io_queued > 0u);
    xSemaphoreGive(task->lock);
    if (kick) {
        xSemaphoreGive(task->io_sem);
    }
}

bool ibr_pal_task_esp32_run_one_io(ibr_pal_task_esp32_t *task) {
    if (task == nullptr || task->lock == nullptr) {
        return false;
    }
    xSemaphoreTake(task->lock, portMAX_DELAY);
    TaskNode *node = task->io_head;
    if (node != nullptr) {
        task->io_head = node->next;
        if (task->io_head == nullptr) {
            task->io_tail = nullptr;
        }
        task->io_queued--;
        task->io_running++;
    }
    xSemaphoreGive(task->lock);

    if (node == nullptr) {
        return false;
    }
    node->fn(node->arg);
    TaskNodeFree(node);

    xSemaphoreTake(task->lock, portMAX_DELAY);
    task->io_running--;
    const bool idle_now = (task->io_running == 0u && (task->manual_io_mode || task->io_queued == 0u));
    xSemaphoreGive(task->lock);
    if (idle_now) {
        xSemaphoreGive(task->idle_sem);
    }
    return true;
}
