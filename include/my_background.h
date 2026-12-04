#ifndef _MY_BACKGROUND_H_
#define _MY_BACKGROUND_H_

#include <atomic>
#include <string>
#include <string.h>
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
///   - BG_WAIT_MS 定时器仅作兜底（防止通知丢失导致任务滞留），不影响响应延迟
///
/// 【去留由任务自己决定（requeue）】
///   - 任务函数返回 true：节点挂回 used_ 尾部、**不析构**，arg / 内联数据原样保留；
///     本轮其它任务先跑，之后它再轮到 —— 适合"一趟没干完，接着干"的工作棒
///   - 返回 false：析构节点、归还槽位，清理回调（FreeFn / destroy）此时才执行
///   - 重排期间节点仍在 used_ 里，Clear() 能摘掉它；但**正在执行的那一个**看不见，
///     它会在返回前把节点挂回队尾 —— 所以"先 Clear 再销毁资源"的调用方必须
///     等任务自行退出后**再 Clear 一次**，否则节点会在 Clear 之后残留（UAF）
///   - **恒返回 true 会让后台线程永不回到 ulTaskNotifyTake**：整条线程被这一批
///     占满，其余组件的任务全部饿死。只有"现在确实还有活可干"才返回 true
///
/// 【线程安全】
///   - task_list_ 内部自带锁
///   - max_tasks_count_ 为 std::atomic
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

    /// @brief 通用调度接口
    /// @tparam T 任务类型，必须继承 BgTask
    template <typename T, typename... Args>
    bool Schedule(const char* name, Args&&... args) {
        static_assert(std::is_base_of_v<BgTask, T>, "任务必须继承自 BgTask");
        static_assert(sizeof(T) == sizeof(BgTask),
                      "任务不能添加成员变量，需要时只能放入 Data 结构中并使用 emplace<Data> 打包");
        static_assert(alignof(T) <= alignof(BgTask), "继承任务 alignment too strict");

        if (!background_) return false;
        auto ok = task_list_.construct([&](BgTask* slot) noexcept {
            new (slot) T(std::forward<Args>(args)...);
            SetTaskName(slot, name);
        });
        if (!ok) return false;

        NotifyTaskAdded();
        return true;
    }

    /// @brief 清理任务
    /// @param name 任务名；空字符串表示清空所有
    /// @return 被清理的任务数量
    /// @note 只清理"尚未开始执行"的任务。
    size_t Clear(const std::string& name);

    /// @brief 获取当前待处理任务数
    size_t GetBackgroundTasks() const { return task_list_.used_size(); }

    /// @brief 当前线程是否就是后台任务线程
    /// @note 供 End() / 析构判断"能不能等自己"：在后台线程上等待自己会直接卡死
    bool OnBackgroundThread() const {
        return background_ && xTaskGetCurrentTaskHandle() == background_;
    }

    /// @brief 打印后台信息（调试用）
    void PrintBackgroundInfo();

private:
    MyBackground();
    ~MyBackground() = default;

    MyBackground(const MyBackground&) = delete;
    MyBackground& operator=(const MyBackground&) = delete;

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
    TaskHandle_t                                background_{nullptr};   // 后台任务句柄
    MyList<BgTask, CONFIG_MAX_BACKGROUND_TASKS, BgLock> task_list_;             // 后台任务列表
};

#endif