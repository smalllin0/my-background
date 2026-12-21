# my-background

​	ESP32 轻量级后台任务调度组件。基于 `MyList` 固定容量对象池，支持任务调度、按名清理。适合从 lwIP 回调、高优先级业务代码等上下文快速提交任务，在单独的后台任务中**串行**执行。使用 `RunFn` 重载可做到零堆分配；`std::function<void()>` 重载因 `std::function` 体积可能有一次堆分配。

## 特性

- **低动态内存**：任务槽位编译期固定；`Data ≤ CONFIG_BG_INLINE_DATA_SIZE`时内联存储，不触发 `new`（`RunFn` 路径可严格零堆；`std::function` 重载通常超出内联阈值而走一次堆，节点析构时自动释放）
- **锁外构造 / 析构**：任务的构造、执行、清理都在 `MyList` 锁外完成
- **入队即唤醒**：`Schedule` 成功后立刻 `xTaskNotifyGive`，后台空闲就马上跑；正忙时通知计数累积，消费完本批回到等待点会立刻再醒，任务不丢
- **可清理**：`Clear(name)` 按任务名删除尚未执行的任务，并取消同名正在执行那个的重排
- **线程安全**：`Schedule` / `Clear` 可从任意线程调用

## 文件结构

```
my-background/
├── include/
│   ├── my_background.h   # MyBackground 类
│   └── my_task.h         # BgTask / TaskWrapper / FunctionalTask
├── src/my_background.cc
├── Kconfig
└── README.md
```

依赖：`my-linklist`（提供 `MyList<T, N>`）。

## 使用指南

### 1. 提交一次性任务（推荐）

`std::function<void()>` 重载最省事：可带捕获，跑完即结束。

```cpp
#include "my_background.h"

int fd = 3;
MyBackground::GetInstance().Schedule("HandleFd", [fd]() {
    ESP_LOGI("App", "handle fd=%d", fd);
});
```

该重载把回调打包进 `FunctionalTask`，`std::function` 本体若超过`CONFIG_BG_INLINE_DATA_SIZE`（默认 24 字节，通常放不下）会走一次堆分配，节点析构时自动释放。需要**严格零堆**时用下面的 `RunFn` + `arg` 方式。

### 1b. 提交无参任务（零堆）

```cpp
#include "my_background.h"

MyBackground::GetInstance().Schedule(
    "LogHello",                          // 任务名
    [](void*) {                          // 无捕获 lambda / 函数指针
        ESP_LOGI("App", "hello from background");
    }
);
```

### 2. 携带上下文与清理回调

```cpp
struct MyCtx { int fd; };

void OnDone(void* arg) {
    auto* ctx = static_cast<MyCtx*>(arg);
    delete ctx;
}

MyBackground::GetInstance().Schedule(
    "HandleConn",
    [](void* arg) -> bool {
        auto* ctx = static_cast<MyCtx*>(arg);
        // 执行耗时逻辑
        return false;                        // false = 本次完成；true = 还有活，重排
    },
    OnDone,                              // 可选清理回调，节点析构时调用一次
    new MyCtx{ fd }
);
```

### 3. 携带多字段的派生任务

`BgTask` 只能通过内联 `storage` 携带一份参数结构体。需要传多个字段时，定义派生类并用 `emplace<Data>()` 打包：

```cpp
#include "my_task.h"

struct ReceiveTask : BgTask {
    struct Data {
        int      fd;
        uint8_t* buf;
        size_t   len;
    };

    ReceiveTask(int fd, uint8_t* buf, size_t len) {
        emplace<Data>(fd, buf, len);
    }

    ~ReceiveTask() override {
        // 只写业务清理；Data 的析构由基类自动完成
        auto* d = get<Data>();
        if (d && d->buf) {
            free(d->buf);
        }
    }

protected:
    bool Run() override {
        auto* d = get<Data>();
        // 处理 d->buf[0..d->len)
        return false;      // false = 本次完成，析构；true = 还有活，重排回队尾
    }
};

MyBackground::GetInstance().Schedule<ReceiveTask>(
    "Recv", fd, buf, len);
```

**约束**：派生类不能添加任何数据成员（需按指定的方法添加），`sizeof(派生类)` 必须等于 `sizeof(BgTask)`。所有字段放入 `Data`，由 `emplace<Data>()`内联或堆分配。

## 调度策略

| 场景 | 行为 |
|:----:|------|
| 任务入队 | 立刻 `xTaskNotifyGive`，后台空闲就马上跑（不攒批） |
| 后台正在消费 | 新任务照常入队，notify 计数累积；回到等待点立即再醒 |
| 一次消费结束仍有剩余 | 补一次 notify，保证不漏 |
| 队列为空 | 回睡，等下一次通知 |

## 任务重载：requeue

任务函数的返回值语义——"重入"：适合常驻

| 返回 | 节点 | 对象 | 下一轮 |
|:----:|------|------|--------|
| `true` | 挂回 `used_` 队尾，**不析构** | `arg` / 内联数据原样保留 | 本轮其它任务跑完后会再次轮到 |
| `false` | 归还 `free_` 槽位 | 析构，`FreeFn` / `~BgTask` 此时执行 | 不再运行 |

典型用法是"一趟没干完，接着干"——比如 TCP 扫描把这一轮遍历中又攒出来的位一次处理干净：

```cpp
bool AsyncServer::TcpScanTask(void* arg) {
    bool more = false;
    registry_->ForEachLive([&](AsyncConnection* conn) {
        /* ...处理这个连接的待办位... */
        if (conn->Work() & kScanMask) more = true;   // 回调里又 Pend 了
    });
    return more;        // 还有活：重排，标记继续持有；否则析构退场
}
```

**组件运用规则**：

1. **只在"这一任务还没干完"时返回 `true`。** 恒 `true` 不是"常驻"，是**忙轮询**：线程永不回到 `ulTaskNotifyTake`、永不阻塞。本工程开着 IDLE 看门狗检查（`CONFIG_ESP_TASK_WDT_CHECK_IDLE_TASK_CPU0`），几秒内就会刷 `task_wdt` 报警，同时 CPU 占满、功耗翻几倍。要周期行为，用 `esp_timer` / `xTimer` 定时 `Schedule`、跑完返回 `false`（`ConnPool::StartReaper` 就是这么做的）。
2. **`Run()` 里不要阻塞。** 后台是单线程单消费者：一个任务卡在 `Run()` 里等信号量、等网络，队列里所有其它任务（Accept、HTTP handler、连接池清理）就全排在它后面。需要一个"会阻塞等待的常驻 worker"，请自己 `xTaskCreate`，别把这条线程占住；或者将任务切分成多个任务，检测条件满足时调度第二项任务接续运行。
3. **`FreeFn` 不告诉你"跑过几轮"。** 它只在节点析构时调用一次：可能是任务自己返回`false` 正常退场，也可能是还没轮到就被 `Clear()` 摘掉——两者无法区分。需要区分时，在任务自己的 `Data` 里记状态。
4. **`Clear(name)` 之后该名字不会再有下一轮。** `Clear` 除了摘掉排队中的节点，还会给"正在执行的那一个"打 `cancelled` 标：它从 `Run()` 返回 `true` 时重排被丢弃，节点就地析构（`FreeFn` 照常执行）。所以释放资源前的顺序是：`Clear` 一次 → 等任务自己的节点计数归零（节点析构时才减）→ 释放资源。仍有一小段空窗（节点已从队列摘下、`running_` 尚未发布；或已定去留、尚未挂回队尾），落在空窗里的 `Clear` 标记不到它，它会多跑一轮；任务只要在进场处检查自己的停止标志，这一轮就没有任何副作用。

## API

### `Schedule`

```cpp
// 一次性任务：可带捕获，跑完即析构（内部用 FunctionalTask）
bool Schedule(const char* name, std::function<void()> fn);

// 函数指针任务：一次入队，靠返回值决定去留（零堆）
bool Schedule(const char* name, RunFn fn, FreeFn free = nullptr, void* arg = nullptr);

// 通用派生任务接口
template <typename T, typename... Args>
bool Schedule(const char* name, Args&&... args);
```

| 重载 | 参数 | 说明 |
|:----:|:----:|------|
| `std::function<void()>` | `name` | 任务名，用于 `Clear()`。长度 ≤ `CONFIG_BG_NAME_LEN - 1` |
| | `fn` | 无参回调，可带捕获；只执行一次，不重排。捕获对象随节点析构释放 |
| `RunFn` | `name` | 同上 |
| | `fn` | 执行函数 `bool(void*)`，必须无捕获；返回 `true` 表示重排 |
| | `free` | 清理回调 `void(void*)`，节点析构前调用一次 |
| | `arg` | 传给 `fn` / `free` 的用户上下文 |

三个重载都返回 `false` 表示队列已满或后台任务创建失败，任务未提交。
需要"跑完重排"时用 `RunFn` 重载并让 `fn` 返回 `true`，`std::function<void()>` 重载不支持重排。

### `Clear`

```cpp
size_t Clear(const std::string& name);
```

- `name` 为空 → 清空所有未执行任务，并取消正在执行那个的重排；
- 否则 → 删除所有名字匹配的未执行任务，并取消**同名**正在执行那个的重排；
- 返回删除数量（正在执行的那一个只被标记、尚未析构，不计入）。

**清理语义**：

- 尚未执行的任务被删除，`free(arg, false)` 被调用；正在执行的任务**不会被打断**：当前这一轮照常跑完，但它返回 `true` 时不会重排，节点就地析构、`free` 随之调用；
- 所以 `Clear` 是一道"到此为止"的屏障：`Clear` 返回后该名字不会再有新一轮；但 `Clear` **不等待**正在执行的那一轮结束。要确认它已经收尾，等任务自己的节点计数归零（节点析构时才减），不要只看 `Run()` 的返回值 —— 任务收尾时往往是"先交还标记、再复查抢回"，标记为 false 时节点可能还活着。
- `Clear` 读"正在执行的那个节点"的 name 时，与后台线程清空该指针共用一把临界区（`running_mux_`）。这保证了它解引用到的一定是活对象：后台清空 `running_` 也要进这把锁，而节点析构永远排在清空之后。少了这把锁，`Clear` 可能在 load 指针后被抢占、后台清空并析构节点、`Clear` 醒来读到已析构对象的 name —— UAF。

### `GetBackgroundTasks`

```cpp
size_t GetBackgroundTasks() const;
```

返回当前待处理任务数（不含正在运行的那一个）。

### `PrintBackgroundInfo`

```cpp
void PrintBackgroundInfo();
```

打印当前 / 峰值任务数、栈水位、可选的任务列表快照（需要 `CONFIG_FREERTOS_USE_STATS_FORMATTING_FUNCTIONS`）。

## 配置项

通过 `idf.py menuconfig` → `MyBackground 组件配置` 修改：

| 宏 | 默认值 | 说明 |
|-----|:-----:|------|
| `CONFIG_MAX_BACKGROUND_TASKS` | 64 | 队列容量（槽位数），每槽 `sizeof(BgTask)` |
| `CONFIG_STACK_SIZE` | 10 | 后台任务栈（KB，代码里 `× 1024`） |
| `CONFIG_CORE_ID` | 0 | 绑定核心（`-1` = 不绑定） |
| `CONFIG_BACKGROUND_TASKS_PRIORITY` | 5 | 后台任务优先级 |
| `CONFIG_BG_NAME_LEN` | 11 | 任务名最大长度（含 `\0`） |
| `CONFIG_BG_INLINE_DATA_SIZE` | 24 | `Data` 内联存储上限（字节），超出走堆 |
| `CONFIG_BG_DEBUG` | n | 每秒打印一行执行统计 |
| `CONFIG_BG_DISPLAY_TASK_HANDLE_COMPLETE` | n | 是否打印任务完成日志 |

## 使用建议

### 1. 任务名保持可识别

`Clear(name)` 依赖任务名精确匹配。建议按事件类型命名，如 `"TcpRecv"`、`"TcpSent"`、`"TimerTick"`。

### 2. `free` 回调必须 noexcept

`free` 在 `BgTask` 析构中调用，而析构是 `noexcept` 的。
所有资源释放逻辑必须保证不抛异常。

### 3. `Schedule` 失败时手动释放资源

```cpp
auto ok = MyBackground::GetInstance().Schedule("Recv", run, free, arg);
if (!ok) {
    free(arg, false);   // 队列满，手动清理，避免泄漏
}
```

### 4. 带捕获的 lambda

`RunFn` 重载要求无捕获（要转成函数指针）；带捕获的直接走 `std::function<void()>` 重载，不必再手工 `new Ctx`：

```cpp
int a = 42;

// ✅ 一次性任务：捕获 lambda，跑完自动释放
MyBackground::GetInstance().Schedule("X", [a]() { /* 用 a */ });

// ✅ 需要重排 → RunFn + arg（无捕获 lambda）
struct Ctx { int a; };
MyBackground::GetInstance().Schedule(
    "X",
    [](void* p) -> bool { auto* c = static_cast<Ctx*>(p); /* c->a */ return false; },
    nullptr,
    new Ctx{42}
);

// ❌ 编译失败：带捕获的 lambda 无法转成 RunFn（函数指针）
MyBackground::GetInstance().Schedule("X", [&](void*) { ... });
```

### 5. 后台任务内慎调 `Schedule`

如果某个任务的 `Run` 里再调 `Schedule` 且队列可能已满，会陷入自我调度循环。尽量避免，或确认队列容量足够。

### 6. 栈水位监控

`BackgroundHandler` 里的 `Run` 会消耗后台任务栈。如果 `Run里调用了 `cJSON_Parse`、`std::string`、深层递归，务必保证`CONFIG_STACK_SIZE` 足够。

可通过 `PrintBackgroundInfo` 查看 `uxTaskGetStackHighWaterMark`返回的历史最低水位——低于 `CONFIG_STACK_SIZE / 8` 时告警。

## 常见问题

**Q：队列满了怎么办？**

`Schedule` 返回 `false`。调用方需决定丢弃、等待还是旁路。建议同步执行 `free(arg, false)` 避免泄漏。

**Q：任务执行顺序是什么？**

FIFO。`Schedule` 顺序提交，后台按入队顺序执行。

**Q：`Clear` 会中断正在执行的任务吗？**

不会打断当前这一轮，但会取消它的重排：`Clear` 给正在执行的同名节点打 `cancelled`标，它返回 `true` 时节点直接析构、不再挂回队尾。所以 `Clear` 是"到此为止"，不是"立刻停下"。

**Q：`Schedule` 之后后台什么时候醒？**

立即唤醒。`NotifyTaskAdded` 在入队成功后直接 `xTaskNotifyGive`；后台正忙时通知计数累积，消费完当前这一批回到 `ulTaskNotifyTake` 会立刻再醒，不会丢任务。（早期版本的"攒批唤醒"及其 `CONFIG_BG_BATCH_SIZE` /`CONFIG_BG_WAIT_MS` 已经移除。）

**Q：`BgTask` 派生类为什么不能加成员变量？**

`MyList` 槽位大小是 `sizeof(BgTask)` 固定值，`Schedule` 在其上placement new。派生类超出会越界。所有数据放进 `Data`，通过`emplace<Data>()` 打包。

**Q：`Data` 能带多大？**

≤ `CONFIG_BG_INLINE_DATA_SIZE`（默认 24 字节）走内联；超过走堆分配。高频任务建议控制在 24 字节内，避免堆碎片。

**Q：可以在 ISR 里 `Schedule` 吗？**

不可以。`Schedule` 内部用了 `std::mutex`，ISR 里不能用。ISR 应先通过 `xTaskNotifyFromISR` 转到普通线程，再 `Schedule`。

**Q：任务执行完 `Data` 怎么释放？**

`BgTask` 基类析构时通过 `destroy` 函数指针自动清理——如果内联存储，调 `Data::~Data()`；如果堆存储，`delete`。**子类析构里不需要手动调 `destroy`**，只需要写业务资源（如 `pbuf_free`、`free`）的释放。

**Q：如果后台任务创建失败会怎样？**

`Schedule` 会返回 `false`——所有后续任务被拒绝，不再静默堆积。此时系统通常已处于不可恢复状态，应由上层决定如何处理（重启、降级、上报）。