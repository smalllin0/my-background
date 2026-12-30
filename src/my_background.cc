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
    EnsureBackgroundTask();
}

bool MyBackground::EnsureBackgroundTask()
{
    // 快路径：任务已就绪
    if (background_.load(std::memory_order_acquire) != nullptr) return true;

    // 慢路径：原子占位，避免并发线程重复创建。
    // 不用 std::mutex：内存耗尽时 pthread mutex 初始化/lock 失败会抛
    // std::system_error，而 ESP-IDF 无异常支持直接 abort()，把软失败变成整机崩溃。
    bool expected = false;
    if (!bg_creating_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        // 已有线程正在创建，稍等几 tick 看结果，避免本次 Schedule 白丢
        for (int i = 0; i < 3; ++i) {
            if (background_.load(std::memory_order_acquire) != nullptr) return true;
            vTaskDelay(1);
        }
        return background_.load(std::memory_order_acquire) != nullptr;
    }

    TaskHandle_t h = nullptr;
    auto result = xTaskCreatePinnedToCore(
        [](void* arg) {
            static_cast<MyBackground*>(arg)->BackgroundHandler();
        },
        "Bg_Task",
        CONFIG_STACK_SIZE * 1024,
        this,
        CONFIG_BACKGROUND_TASKS_PRIORITY,
        &h,
        CONFIG_CORE_ID == -1 ? tskNO_AFFINITY : CONFIG_CORE_ID
    );
    bool ok = (result == pdPASS);
    if (ok) {
        // 任务在收到第一个通知前只会阻塞在 ulTaskNotifyTake，这里先发布句柄再让
        // Schedule 的 NotifyTaskAdded 唤醒它，因此不会出现在句柄可见前被使用的窗口
        background_.store(h, std::memory_order_release);
    } else {
        ESP_LOGE(TAG, "Failed to create background manager task.");
    }
    bg_creating_.store(false, std::memory_order_release);
    return ok;
}

// ============================================================
// 清理
// ============================================================

size_t MyBackground::Clear(const std::string& name)
{
    // 1. 摘掉排队中的（正在执行的那个不在 used_ 里，这一步看不见它）
    size_t count;
    if (name.empty()) {
        count = static_cast<size_t>(task_list_.used_size());
        task_list_.clear();
    } else {
        count = static_cast<size_t>(task_list_.erase_if([&](const BgTask& task) noexcept {
            return name == task.name;
        }));
    }

    // 2. 给正在执行的那一个打标：它从 Run() 返回 true 时重排会被丢弃
    {
        portENTER_CRITICAL(&running_mux_);
        BgTask* running = running_.load(std::memory_order_acquire);
        if (running && (name.empty() || name == running->name)) {
            running->cancelled.store(true, std::memory_order_release);
        }
        portEXIT_CRITICAL(&running_mux_);
    }

    return count;
}

// ============================================================
// 调试
// ============================================================

void MyBackground::PrintBackgroundInfo()
{
    TaskHandle_t h = background_.load(std::memory_order_acquire);
    if (!h) return;

    auto& bg = MyBackground::GetInstance();
    auto task_size = CONFIG_MAX_BACKGROUND_TASKS;
    auto used  = task_list_.used_size();
    auto left  = task_size - used;
    auto max_cnt = bg.max_tasks_count_.load(std::memory_order_relaxed);

    if (left <  (task_size >> 3)) {                                             
        ESP_LOGE(TAG, "slots: %u/%u peak: %u", (unsigned)used, (unsigned)task_size, (unsigned)max_cnt);    // 1/8
    } else if (left < (task_size >> 2)) {                                            
        ESP_LOGW(TAG, "slots: %u/%u peak: %u", (unsigned)used, (unsigned)task_size, (unsigned)max_cnt);    // 1/4 
    } else {                                                                    
        ESP_LOGI(TAG, "slots: %u/%u peak: %u", (unsigned)used, (unsigned)task_size, (unsigned)max_cnt);
    }



    UBaseType_t watermark_words = uxTaskGetStackHighWaterMark(h);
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
    TaskHandle_t h = background_.load(std::memory_order_acquire);
    if (h && !processing_.load(std::memory_order_relaxed)) xTaskNotifyGive(h);
}

// ============================================================
// 运行统计（仅后台线程访问，单消费者，无需加锁）
// ============================================================

#if CONFIG_BG_DEBUG

/// @brief 记录任务运行时间（us)
void MyBackground::StatRecord(const char* name, uint32_t cost_us)
{
    ++stats_win_runs_;
    stats_win_work_us_ += cost_us;

    for (uint8_t i = 0; i < stats_used_; ++i) {
        if (strncmp(stats_[i].name, name, CONFIG_BG_NAME_LEN) == 0) {
            ++stats_[i].runs;
            stats_[i].total_us += cost_us;
            return;
        }
    }

    // 表满则忽略新名字：只影响统计显示，不影响任务执行
    if (stats_used_ < kMaxStatNames) {
        NameStat& s = stats_[stats_used_++];
        strncpy(s.name, name, CONFIG_BG_NAME_LEN - 1);
        s.name[CONFIG_BG_NAME_LEN - 1] = '\0';
        s.runs     = 1;
        s.total_us = cost_us;
    }
    if (cost_us > 10000) ESP_LOGW(TAG, "后台任务 %s 运行时间可能过长：%u us", name, cost_us);
}

/// @brief 统计显示
void MyBackground::StatDumpIfDue()
{
    constexpr uint64_t kWindowUs = 1000000;      // 统计窗口：1 秒

    const uint64_t now     = static_cast<uint64_t>(esp_timer_get_time());
    const uint64_t elapsed = now - stats_win_start_us_;
    if (elapsed < kWindowUs) return;

    char buf[256];
    // 百分比保留一位小数：0.4% 这种量级用整数百分比会被截成 0%
    unsigned busy_pm = static_cast<unsigned>(stats_win_busy_us_ * 1000 / elapsed);
    unsigned work_pm = static_cast<unsigned>(stats_win_work_us_ * 1000 / elapsed);
    // 窗口时长取真实值：检查点在消费循环结束处，只会 >= 1000ms（空闲时可能长得
    // 多），写死 "1s" 会让百分比看起来对不上。百分比的分母本来就是 elapsed。
    unsigned win_ms  = static_cast<unsigned>(elapsed / 1000);
    // peak 用"历史最大同时排队数 / 队列容量"：一次读原子即可，不必再取列表锁。
    // 队列在打印点必然是空的（循环已退出），实时占用没有意义，所以不单独报 slots。
    int n = snprintf(buf, sizeof(buf),
                     "win=%ums runs=%03u peak=%03u/%03u busy=%02u.%u%% work=%02u.%u%% |",
                     win_ms,
                     static_cast<unsigned>(stats_win_runs_),
                     static_cast<unsigned>(max_tasks_count_.load(std::memory_order_relaxed)),
                     static_cast<unsigned>(CONFIG_MAX_BACKGROUND_TASKS),
                     busy_pm / 10, busy_pm % 10,
                     work_pm / 10, work_pm % 10);

    for (uint8_t i = 0; i < stats_used_ && n > 0 && n < static_cast<int>(sizeof(buf)); ++i) {
        const NameStat& s = stats_[i];
        int w = snprintf(buf + n, sizeof(buf) - n, " %s x%03u avg%uus",
                         s.name,
                         static_cast<unsigned>(s.runs),
                         static_cast<unsigned>(s.runs ? s.total_us / s.runs : 0));
        if (w <= 0) break;
        n += w;
    }
    ESP_LOGI(TAG, "%s", buf);

    for (uint8_t i = 0; i < stats_used_; ++i) {
        stats_[i].runs     = 0;
        stats_[i].total_us = 0;
    }
    stats_win_runs_     = 0;
    stats_win_busy_us_  = 0;
    stats_win_work_us_  = 0;
    stats_win_start_us_ = now;
}
#endif  // CONFIG_BG_DEBUG

// ============================================================
// 单任务执行
// ============================================================

/// @brief 执行单个任务；debug 时顺带记录耗时与名字
/// @return 任务自己的去留决定（true = 还有活，重排回队尾）
/// @note 把 #if CONFIG_BG_DEBUG 收进函数内部：变量的声明与使用始终落在同一分支，
///       调用点无条件。关闭调试时不存在"变量未声明"这类只在另一配置下才暴露的错误。
///       重排时槽位不析构，名字缓冲照常按"本轮"记录，统计里会看到同一个任务被多次计数。
bool MyBackground::RunOneTask(BgTask& task)
{
    #if CONFIG_BG_DEBUG
        const uint64_t t0 = static_cast<uint64_t>(esp_timer_get_time());

        // 名字要先拷到栈缓冲：返回 false 时槽位在 consume_front 里就被析构了
        char name[CONFIG_BG_NAME_LEN];
        strncpy(name, task.name, CONFIG_BG_NAME_LEN - 1);
        name[CONFIG_BG_NAME_LEN - 1] = '\0';

        const bool again = task.Invoke();

        StatRecord(name, static_cast<uint32_t>(
                             static_cast<uint64_t>(esp_timer_get_time()) - t0));
        return again;
    #else
        return task.Invoke();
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

        while (task_list_.consume_front([this](BgTask& task) noexcept -> bool {
                   running_.store(&task, std::memory_order_release);
                   const bool again = RunOneTask(task);

                   portENTER_CRITICAL(&running_mux_);
                   bool cancelled = task.cancelled.load(std::memory_order_acquire);
                   running_.store(nullptr, std::memory_order_release);
                   portEXIT_CRITICAL(&running_mux_);
                   return again && !cancelled;
               })) {
        }
        processing_.store(false, std::memory_order_relaxed);
        if (task_list_.used_size()) {
            TaskHandle_t h = background_.load(std::memory_order_acquire);
            if (h) xTaskNotifyGive(h);
        }
        #if CONFIG_BG_DEBUG
            stats_win_busy_us_ += static_cast<uint64_t>(esp_timer_get_time() - busy_start);            
            StatDumpIfDue();
        #endif
    }

    // 正常流程永远不会到这里
    ESP_LOGE(TAG, "Background manager task run out of range!");
    background_.store(nullptr, std::memory_order_release);
    vTaskDelete(nullptr);
}