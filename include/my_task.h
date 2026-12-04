#ifndef MY_TASK_H_
#define MY_TASK_H_

#include "sdkconfig.h"


/// @brief 任务运行函数
/// @return true = 还有活没干完，请把本节点重排回队列尾部（不析构，下一轮再跑）；
///         false = 本次任务完成，析构节点并归还槽位
/// @note 恒返回 true 会让后台线程一直在本批里轮转、永不回等待点（见 my_background.h）
using RunFn  = bool (*)(void* arg);
/// @brief 节点析构时的清理函数（节点只析构一次，不论跑过多少轮）
/// @note 不再传 executed：requeue 让同一节点可跑任意多轮，退出时它必然"跑过"，
///       这个标志对通用清理逻辑没有意义。需要区分"没来得及跑就被清掉"的任务，
///       请在各自的 Data 里自己记状态。
using FreeFn = void (*)(void* arg);

/// @brief 后台任务基类
/// @note 派生类不得添加任何数据成员
///       所有任务参数通过 arg 访问，由 emplace<T>() 自动选择内联或堆存储
struct BgTask {
    static constexpr size_t STORAGE_SIZE = CONFIG_BG_INLINE_DATA_SIZE;

    using Destroyer = void (*)(void*, bool) noexcept;

    void*   arg{nullptr};                       // 用户参数指针
    bool    data_on_heap{false};                // 参数数据是否存放在堆上
    char    name[CONFIG_BG_NAME_LEN]{};         // 任务名称（零初始化）
    Destroyer destroy{nullptr};                 // 用户释放参数的函数
    alignas(std::max_align_t) std::byte storage[STORAGE_SIZE];

    /// @brief 后台任务运行入口
    /// @return Run() 的返回值：true = 重排（节点挂回队尾，不析构）
    /// @note 不记录"是否跑过"：重排让同一节点可以跑任意多轮，退出时必然跑过，
    ///       这个状态对通用清理没有区分度。个别任务确实需要（比如"没来得及跑
    ///       就被 Clear 掉"要代为收尾），请在它自己的 Data 里显式记。
    bool Invoke() {
        return Run();
    }

    virtual ~BgTask() {
        if (arg && destroy) {
            destroy(arg, data_on_heap);
            arg = nullptr;
        }
    }

    /// @brief 任务的参数对象构造函数
    template <typename T, typename... Args>
    T* emplace(Args&&... args) {
        if constexpr (sizeof(T) <= STORAGE_SIZE &&
                      alignof(T) <= alignof(std::max_align_t)) {
            arg = new (storage) T(std::forward<Args>(args)...);
            data_on_heap = false;
        } else {
            arg = new T(std::forward<Args>(args)...);
            data_on_heap = true;
        }
        destroy = [](void* ctx, bool on_heap) noexcept {
            auto* d = static_cast<T*>(ctx);
            if (on_heap) {
                delete d;
            } else {
                d->~T();
            }
        };

        return static_cast<T*>(arg);
    }

    /// @brief 任务参数安全转换函数（非 const 版）
    template <typename T>
    T* get() noexcept { return static_cast<T*>(arg); }

    /// @brief 任务参数安全转换函数（const 版）
    template <typename T>
    const T* get() const noexcept { return static_cast<const T*>(arg); }
protected:
    /// @brief 任务后台运行逻辑，通过 Invoke() 调用
    /// @return true = 还有活，重排回队尾；false = 完成，析构节点
    virtual bool Run() = 0;
};

/// @brief 常用任务包装（携带上下文指针 + 可选清理回调）
struct TaskWrapper : BgTask {
    struct Data {
        void*   ctx{nullptr};       // 用户上下文
        RunFn   run_fn{nullptr};    // 运行函数
        FreeFn  free_fn{nullptr};   // 清理函数
    };

    TaskWrapper(void* ctx, RunFn run, FreeFn free = nullptr) {
        emplace<Data>(ctx, run, free);
    }

    ~TaskWrapper() override {
        auto* d = get<Data>();
        if (d && d->free_fn) d->free_fn(d->ctx);
    }

protected:
    /// @brief 运行用户提供的 run_fn，返回值即去留决定
    bool Run() override {
        auto* d = get<Data>();
        if (d && d->run_fn) return d->run_fn(d->ctx);   // true = 重排
        return false;
    }
};


#endif /* MY_TASK_H_ */