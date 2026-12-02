#include "my_background.h"
#include "sdkconfig.h"
#include <esp_log.h>
#include <esp_timer.h>
#include <cstdio>

#define TAG "MyBackground"

// ============================================================
// 构造 / 析构
// ============================================================

MyBackground::MyBackground()
{
    // 创建后台管理任务（使用 task notify 触发）
    auto result = xTaskCreatePinnedToCore(
        [](void* arg) {
            static_cast<MyBackground*>(arg)->BackgroundHandler();
        },
        "Bg_Task",
        CONFIG_STACK_SIZE * 1024,
        this,
        CONFIG_BACKGROUND_TASKS_PRIORITY,
        &background_,
        CONFIG_CORE_ID == -1 ? tskNO_AFFINITY : CONFIG_CORE_ID
    );
    if (result != pdPASS) {
        ESP_LOGE(TAG, "Failed to create background manager task.");
        background_ = nullptr;
    }
}

// ============================================================
// 清理
// ============================================================

size_t MyBackground::Clear(const std::string& name)
{
    // 清空所有任务
    if (name.empty()) {
        size_t count = static_cast<size_t>(task_list_.used_size());
        task_list_.clear();
        return count;
    }

    // 按名字清空指定任务
    return static_cast<size_t>(task_list_.erase_if([&](const BgTask& task) noexcept {
        return name == task.name;
    }));
}

// ============================================================
// 调试
// ============================================================

void MyBackground::PrintBackgroundInfo()
{
    if (!background_) return;

    auto& bg = MyBackground::GetInstance();
    auto task_size = CONFIG_MAX_BACKGROUND_TASKS;
    auto current = task_list_.used_size();
    auto left = task_size - current;
    auto max_cnt = bg.max_tasks_count_.load(std::memory_order_relaxed);

    if (left <  (task_size >> 3)) {                                             
        ESP_LOGE(TAG, "current: %u, peak: %u", (unsigned)current, (unsigned)max_cnt);    // 1/8
    } else if (left < (task_size >> 2)) {                                            
        ESP_LOGW(TAG, "current: %u, peak: %u", (unsigned)current, (unsigned)max_cnt);    // 1/4 
    } else {                                                                    
        ESP_LOGI(TAG, "current: %u, peak: %u", (unsigned)current, (unsigned)max_cnt);
    }



    UBaseType_t watermark_words = uxTaskGetStackHighWaterMark(bg.background_);
    uint32_t watermark_bytes = watermark_words * sizeof(StackType_t);
    uint32_t total = CONFIG_STACK_SIZE * 1024;      // Kconfig 是 KB，水位是字节

    if (watermark_bytes < (total >> 3)) {                               
        ESP_LOGE(TAG, "Stack watermark CRITICAL: %u/%u bytes free",     // 1/8
            (unsigned)watermark_bytes, (unsigned)total);
     } else if (watermark_bytes < (total >> 2)) {                       
        ESP_LOGW(TAG, "Stack watermark WARNING: %u/%u bytes free",      // 1/4
            (unsigned)watermark_bytes, (unsigned)total);
     } else {
        ESP_LOGI(TAG, "Stack watermark: %u/%u bytes free",
            (unsigned)watermark_bytes, (unsigned)total);
     }

    #ifdef CONFIG_FREERTOS_USE_STATS_FORMATTING_FUNCTIONS
    char task_list_buffer[1024];
    vTaskList(task_list_buffer);

    printf("Name        State     Pri      Stack  Num\n"
           "-----------------------------------------\n"
           "%s\n", task_list_buffer);
    printf("help: X(Running) B(Blocked) R(Ready) D(Deleted) S(Suspended)\n"
           "  Pri:    Priority, higher value indicates higher priority.\n"
           "  Stack:  Mini remaining stack space during task execution (in words).\n"
           "  Num:    Task creation sequence number.\n");
    #endif
}

// ============================================================
// 内部辅助
// ============================================================

void MyBackground::SetTaskName(BgTask* slot, const char* name)
{
    if (!name) {
        slot->name[0] = '\0';
        return;
    }

    strncpy(slot->name, name, CONFIG_BG_NAME_LEN - 1);
    slot->name[CONFIG_BG_NAME_LEN - 1] = '\0';
}

void MyBackground::NotifyTaskAdded()
{
    // 更新历史最大任务数
    size_t cur  = static_cast<size_t>(task_list_.used_size());
    size_t prev = max_tasks_count_.load(std::memory_order_relaxed);
    while (cur > prev &&
           !max_tasks_count_.compare_exchange_weak(prev, cur,
                                                   std::memory_order_relaxed)) {
    }

    // 立即唤醒，不再"攒批"。
    if (background_ && !processing_.load(std::memory_order_relaxed)) xTaskNotifyGive(background_);
}

// ============================================================
// 运行统计（仅后台线程访问，单消费者，无需加锁）
// ============================================================

#if CONFIG_BG_DEBUG

/// @brief 记录任务运行时间（us)
void MyBackground::StatRecord(const char* name, uint32_t cost_us)
{
    ++stats_win_tasks_;
    stats_win_cpu_us_ += cost_us;

    for (uint8_t i = 0; i < stats_used_; ++i) {
        if (strncmp(stats_[i].name, name, CONFIG_BG_NAME_LEN) == 0) {
            ++stats_[i].count;
            stats_[i].total_us += cost_us;
            return;
        }
    }

    // 表满则忽略新名字：只影响统计显示，不影响任务执行
    if (stats_used_ < kMaxStatNames) {
        NameStat& s = stats_[stats_used_++];
        strncpy(s.name, name, CONFIG_BG_NAME_LEN - 1);
        s.name[CONFIG_BG_NAME_LEN - 1] = '\0';
        s.count    = 1;
        s.total_us = cost_us;
    }
}

/// @brief 统计显示
void MyBackground::StatDumpIfDue()
{
    constexpr uint64_t kWindowUs = 1000000;      // 统计窗口：1 秒

    const uint64_t now     = static_cast<uint64_t>(esp_timer_get_time());
    const uint64_t elapsed = now - stats_win_start_us_;
    if (elapsed < kWindowUs) return;

    char buf[192];
    // cpu 用一位小数：0.4% 这种量级用整数百分比会被截成 0%
    unsigned busy_pm = static_cast<unsigned>(stats_win_busy_us_ * 1000 / elapsed);
    unsigned cpu_pm  = static_cast<unsigned>(stats_win_cpu_us_ * 1000 / elapsed);
    int n = snprintf(buf, sizeof(buf), "1s: tasks=%03u busy=%02u.%u%% cpu=%02u.%u%% peak=%03u |",
                     static_cast<unsigned>(stats_win_tasks_),
                     busy_pm / 10, busy_pm % 10,
                     cpu_pm / 10,  cpu_pm % 10,
                     static_cast<unsigned>(max_tasks_count_.load(std::memory_order_relaxed)));

    for (uint8_t i = 0; i < stats_used_ && n > 0 && n < static_cast<int>(sizeof(buf)); ++i) {
        const NameStat& s = stats_[i];
        int w = snprintf(buf + n, sizeof(buf) - n, " %s*%03u/%04uus",
                         s.name,
                         static_cast<unsigned>(s.count),
                         static_cast<unsigned>(s.count ? s.total_us / s.count : 0));
        if (w <= 0) break;
        n += w;
    }
    ESP_LOGI(TAG, "%s", buf);

    for (uint8_t i = 0; i < stats_used_; ++i) {
        stats_[i].count    = 0;
        stats_[i].total_us = 0;
    }
    stats_win_tasks_    = 0;
    stats_win_busy_us_  = 0;
    stats_win_cpu_us_   = 0;
    stats_win_start_us_ = now;
}
#endif  // CONFIG_BG_DEBUG

// ============================================================
// 单任务执行
// ============================================================

/// @brief 执行单个任务；debug 时顺带记录耗时与名字
/// @note 把 #if CONFIG_BG_DEBUG 收进函数内部：变量的声明与使用始终落在同一分支，
///       调用点无条件。关闭调试时不存在"变量未声明"这类只在另一配置下才暴露的错误。
void MyBackground::RunOneTask(BgTask& task)
{
    #if CONFIG_BG_DEBUG
        const uint64_t t0 = static_cast<uint64_t>(esp_timer_get_time());

        // 槽位在本函数返回后即被析构，名字必须先拷到栈缓冲
        char name[CONFIG_BG_NAME_LEN];
        strncpy(name, task.name, CONFIG_BG_NAME_LEN - 1);
        name[CONFIG_BG_NAME_LEN - 1] = '\0';

        task.Invoke();

        StatRecord(name, static_cast<uint32_t>(
                             static_cast<uint64_t>(esp_timer_get_time()) - t0));
    #else
        task.Invoke();
    #endif
}

// ============================================================
// 后台管理任务
// ============================================================

void MyBackground::BackgroundHandler()
{
    #if CONFIG_BG_DEBUG
        stats_win_start_us_ = esp_timer_get_time();
    #endif

    for (;;) {
        // 等待通知
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        processing_.store(true, std::memory_order_relaxed);

        #if CONFIG_BG_DEBUG
            uint64_t busy_start = esp_timer_get_time();
        #endif

        // 逐节点消费：
        //   - 每个节点从 used 链弹出、执行、放回 free 链
        //   - used 链在消费期间始终可见，Clear 的 erase_if 能看到剩余任务
        //   - 只有"正在执行的那一个"在窗口期对 Clear 不可见，
        //     但它 executed 已为 true，不属于漏删
        //   - 回调返回 true = 重排（节点挂回队尾，不析构）；后台任务目前
        //     一律"跑完即完成"，所以恒返回 false。要让任务自决去留时，
        //     这里换成 return RunOneTask(task); 即可（需 Run 链返回 bool）
        while (task_list_.consume_front([this](BgTask& task) noexcept -> bool {
                   RunOneTask(task);
                   return false;
               })) {
        }
        processing_.store(false, std::memory_order_relaxed);
        if (task_list_.used_size()) {
            xTaskNotifyGive(background_);
        }
        #if CONFIG_BG_DEBUG
            stats_win_busy_us_ += static_cast<uint64_t>(esp_timer_get_time() - busy_start);
            StatDumpIfDue();
        #endif
    }

    // 正常流程永远不会到这里
    ESP_LOGE(TAG, "Background manager task run out of range!");
    background_ = nullptr;
    vTaskDelete(nullptr);
}