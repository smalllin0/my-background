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


/// @brief 后台任务管理类
///
/// 【调度策略】
///   - 入队即唤醒：每个任务入队后立刻 xTaskNotifyGive，后台线程空闲就马上跑
///   - bg 正忙时 notify 计数累积，消费完当前批回到等待点会立即再醒，任务不丢
///
/// 【去留由任务自己决定（requeue）】
///   - 任务函数返回 true：节点挂回 used_ 尾部、**不析构**，arg / 内联数据原样保留；
///     本轮其它任务先跑，之后它再轮到 —— 适合"一趟没干完，接着干"的工作棒
///   - 返回 false：析构节点、归还槽位，清理回调（FreeFn / destroy）此时才执行
///   - 重排期间节点仍在 used_ 里，Clear() 能摘掉它；**正在执行的那一个**虽然
///     也不在 used_ 里，但 Clear() 会按 running_ 单独给它打 cancelled 标，
///     它返回 true 时重排被丢弃 —— 所以 Clear(name) 之后该名字不会再有下一轮，
///     调用方"先 Clear 再释放资源"不必再循环补清
///   - 唯一的空窗是"已从 used_ 摘下、尚未发布 running_"与"已定去留、尚未挂回"
///     这两小段：落在空窗里的 Clear 只标记不到它，它会多跑一轮。任务若能自行
///     观察停止标志（如 AsyncServer::stopping_），这一轮会在进场处直接退出
///   - **恒返回 true 不是"常驻"，是忙轮询**：线程永不回到 ulTaskNotifyTake、
///     永不阻塞。本工程开着 CONFIG_ESP_TASK_WDT_CHECK_IDLE_TASK_CPU0，IDLE 会被
///     饿死，5 秒后 task_wdt 报警（PANIC 未开，不重启，但会持续刷堆栈）；
///     同时 CPU 占满、功耗翻几倍。只有"这一棒还没干完"才返回 true
///   - **Run 里不要阻塞**：后台是单线程单消费者，一个任务卡在 Run 里等信号量/
///     等网络，队列里其它任务（Accept、HTTP handler、连接池清理）就全都排在它
///     后面 —— 这才是真正的饿死。需要"会阻塞等待的常驻 worker"，请自己
///     xTaskCreate，这条线程只负责"短任务、尽快返回"
///   - 需要周期行为时用 esp_timer / xTimer 定时 Schedule，跑完返回 false
///     （ConnPool::StartReaper 就是定时器节拍，不是靠恒返回 true）
///
/// 【线程安全】
///   - task_list_ 内部自带锁
///   - max_tasks_count_ 为 std::atomic
///   - running_ 的"取值 → 解引用 → 清空"由 running_mux_ 保护（只覆盖解引用那一
///     小段，不覆盖 Run()），所以 Clear 解引用到的节点必然是活对象
///   - Schedule 可从任意线程调用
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
    // ------------------------------------------------------------
    // 运行统计（仅后台线程写，单消费者，无需加锁）
    //
    // 为什么不用"每个任务打一行日志"：日志打印属于慢速操作
    static constexpr uint8_t kMaxStatNames = 8;

    struct NameStat {
        char     name[CONFIG_BG_NAME_LEN];
        uint32_t runs;          // 执行次数：重排会重复计数，不是"多少个任务"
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

    std::atomic<bool>                           processing_{false};
    std::atomic<size_t>                         max_tasks_count_{0};    // 历史最大任务数
    std::atomic<BgTask*>                        running_{nullptr};      // 正在运行的任务
    portMUX_TYPE                                running_mux_ = portMUX_INITIALIZER_UNLOCKED;
    std::atomic<bool>                           bg_creating_{false};    // 后台任务重建的原子占位锁（不用 std::mutex：OOM 时 lock 会抛异常 abort）
    std::atomic<TaskHandle_t>                   background_{nullptr};   // 后台任务句柄
    MyList<BgTask, CONFIG_MAX_BACKGROUND_TASKS, BgLock> task_list_;     // 后台任务列表
};

#endif