#ifndef MY_TASK_H_
#define MY_TASK_H_

#include <atomic>
#include <cstddef>
#include <functional>

#include "sdkconfig.h"


/// @brief 任务运行函数
/// @return true = 还有活没干完，请把本节点重排回队列尾部（不析构，下一轮再跑）；
///         false = 本次任务完成，析构节点并归还槽位
/// @note 恒返回 true 是忙轮询，不是"常驻"：线程永不回等待点，IDLE 会被看门狗
///       抓、CPU 也降不下来（见 my_background.h 的调度策略）
using RunFn  = bool (*)(void* arg);

/// @brief 节点析构时的清理函数（节点只析构一次，不论跑过多少轮）
using FreeFn = void (*)(void* arg);

/// @brief 后台任务基类
/// @note 派生类不得添加任何数据成员
///       所有任务参数通过 arg 访问，由 emplace<T>() 自动选择内联或堆存储
struct BgTask {
    static constexpr size_t STORAGE_SIZE = CONFIG_BG_INLINE_DATA_SIZE;

    using Destroyer = void (*)(void*, bool) noexcept;

    void*               arg{nullptr};                   // 用户参数指针
    bool                data_on_heap{false};            // 参数数据是否存放在堆上
    std::atomic<bool>   cancelled{false};               // 是否被 Clear 明确取消
    char                name[CONFIG_BG_NAME_LEN]{};     // 任务名称（零初始化）
    Destroyer           destroy{nullptr};               // 用户释放参数的函数
    alignas(std::max_align_t) std::byte storage[STORAGE_SIZE];

    /// @brief 后台任务运行入口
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

/// @brief 函数任务：包装 std::function<void()，跑完即结束（不重排）
/// @note 供 MyBackground::Schedule(name, std::function<void()>) 使用。
///       回调可带捕获（std::function 会自行持有捕获对象）；std::function 本体
///       通过 emplace<Data>() 内联或堆存储，节点析构时由 destroy 自动销毁。
struct FunctionalTask : BgTask {
    struct Data {
        std::function<void()> f;
    };

    explicit FunctionalTask(std::function<void()> fn) {
        emplace<Data>(std::move(fn));
    }

protected:
    bool Run() override {
        auto* d = get<Data>();
        if (d && d->f) d->f();
        return false;   // void() 回调不提供去留决定，跑完即析构
    }
};

#endif /* MY_TASK_H_ */