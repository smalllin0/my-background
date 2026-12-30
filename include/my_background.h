#ifndef _MY_BACKGROUND_H_
#define _MY_BACKGROUND_H_

#include <atomic>
#include <string>
#include <string.h>
#include <functional>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/timers.h"
#include "my_linklist.h"
#include "my_task.h"
#include "sdkconfig.h"

struct BgLock {
    static portMUX_TYPE mux;
    void lock() noexcept { portENTER_CRITICAL(&mux); }
    void unlock() noexcept { portEXIT_CRITICAL(&mux); }
};

/// @brief 后台任务调度器
class MyBackground {
public:
    static MyBackground& GetInstance() {
        static MyBackground background;
        return background;
    }

    /// @brief 调度任务（便捷接口）
    /// @param name 任务名
    /// @param fn   任务函数，签名 bool(void* arg)，返回 true 表示重排
    /// @param free 可选清理回调，签名 void(void* arg)，节点析构时调用一次
    /// @param arg  传给 fn 和 free 的用户上下文指针
    bool Schedule(const char* name, RunFn fn, FreeFn free = nullptr, void* arg = nullptr) {
        return Schedule<TaskWrapper>(name, arg, fn, free);
    }

    /// @brief 调度 function 函数任务（便捷接口）
    /// @param name 任务名，用于 Clear()
    /// @param fn   无参回调，可带捕获（由 std::function 持有捕获对象）；
    ///             只执行一次，返回后节点即析构并释放捕获对象
    /// @return true = 已入队；false = name/fn 非法或队列已满
    /// @note 需要"跑完重排"时用 Schedule(name, RunFn, ...) 或模板接口返回 true。
    bool Schedule(const char* name, std::function<void()> fn) {
        if (!fn || name == nullptr) return false;
        return Schedule<FunctionalTask>(name, std::move(fn));
    }

    /// @brief 通用调度接口
    /// @tparam T 任务类型，必须继承 BgTask
    template <typename T, typename... Args>
    bool Schedule(const char* name, Args&&... args) {
        static_assert(std::is_base_of_v<BgTask, T>, "任务必须继承自 BgTask");
        static_assert(sizeof(T) == sizeof(BgTask),
                      "任务不能添加成员变量，需要时只能放入 Data 结构中并使用 emplace<Data> 打包");
        static_assert(alignof(T) <= alignof(BgTask), "继承任务 alignment too strict");

        // 后台任务可能因内存紧张在构造时创建失败，这里按需重建（带锁、幂等）
        if (!EnsureBackgroundTask()) return false;
        auto ok = task_list_.construct([&](BgTask* slot) noexcept {
            new (slot) T(std::forward<Args>(args)...);
            SetTaskName(slot, name);
        });
        if (!ok) return false;

        NotifyTaskAdded();
        return true;
    }

    /// @brief 清理任务
    /// @return 从队列里摘掉的节点数（正在执行的那一个只被标记、尚未析构，不计入）
    /// @note 任务被清理后不会再被重排，任务名为空字符串表示清空所有
    /// @warning 正在运行的任务不会立即删除，如果此时析构会造成 UAF
    size_t Clear(const std::string& name);

    /// @brief 获取当前待处理任务数
    size_t GetBackgroundTasks() const { return task_list_.used_size(); }

    /// @brief 当前线程是否就是后台任务线程
    /// @note 供 End() / 析构判断"能不能等自己"：在后台线程上等待自己会直接卡死
    bool OnBackgroundThread() const {
        TaskHandle_t h = background_.load(std::memory_order_acquire);
        return h && xTaskGetCurrentTaskHandle() == h;
    }

    /// @brief 打印后台信息（调试用）
    void PrintBackgroundInfo();

private:
    MyBackground();
    ~MyBackground() = default;

    MyBackground(const MyBackground&) = delete;
    MyBackground& operator=(const MyBackground&) = delete;

    /// @brief 确保后台任务存在；构造时若因内存不足创建失败，后续 Schedule 会按需重建
    /// @return true = 后台任务已就绪，false = 仍无法创建（如内存仍不足）
    bool EnsureBackgroundTask();
    void SetTaskName(BgTask* slot, const char* name);
    void NotifyTaskAdded();
    /// @brief 执行单个任务
    /// @return 任务自己的去留决定：true = 重排，false = 完成
    bool RunOneTask(BgTask& task);
    void BackgroundHandler();

#if CONFIG_BG_DEBUG

    static constexpr uint8_t kMaxStatNames = 8;

    struct NameStat {
        char     name[CONFIG_BG_NAME_LEN];
        uint32_t runs;                  // 执行次数：重排会重复计数，不是"多少个任务"
        uint32_t total_us;
    };

    NameStat stats_[kMaxStatNames] = {};
    uint8_t  stats_used_{0};
    uint32_t stats_win_runs_{0};       // 本统计窗口内的执行次数（一个节点重排多次会重复计数）
    uint64_t stats_win_start_us_{0};   // 本统计窗口起点
    uint64_t stats_win_busy_us_{0};    // 后台线程被占用的墙钟时间（含调度、等锁、框架开销）
    uint64_t stats_win_work_us_{0};    // 回调内部净耗时总和（不含框架开销）

    void StatRecord(const char* name, uint32_t cost_us);
    void StatDumpIfDue();
#endif

    std::atomic<bool>                           bg_creating_{false};    // 后台任务重建的原子占位锁（不用 std::mutex：OOM 时 lock 会抛异常 abort）
    std::atomic<bool>                           processing_{false};
    portMUX_TYPE                                running_mux_ = portMUX_INITIALIZER_UNLOCKED;
    std::atomic<size_t>                         max_tasks_count_{0};    // 历史最大任务数
    std::atomic<BgTask*>                        running_{nullptr};      // 正在运行的任务
    std::atomic<TaskHandle_t>                   background_{nullptr};   // 后台任务句柄
    MyList<BgTask, CONFIG_MAX_BACKGROUND_TASKS, BgLock> task_list_;     // 后台任务列表
};

#endif