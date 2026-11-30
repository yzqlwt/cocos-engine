# Cocos v3.8.8 Android 内存诊断指南

适用分支为 `codex/v3.8.8-optimization`。这套诊断机制由编译宏 `CC_USE_GLES3_GPU_MEM_DIAG` 统一控制，结合 **Perfetto 曲线**、**logcat 摘要** 与 **JSONL 事件明细**，用于定位 Android GLES3 显存与 Native/V8 内存增长。

---

## 1. 构建准备与前置条件

- **渲染后端与架构**：游戏使用 **GLES3**。CPU 分配调用栈回溯仅在 `arm64-v8a`（`__aarch64__`）生效（大分配 `>= 16 KiB` 最多回溯 20 帧，小分配最多 12 帧，输出最多 10 帧）；其他架构仅统计字节数与作用域 `tag`，栈信息显示 `<no_frames>`。
- **开启开关**：
  - [templates/common/CMakeLists.txt](file:///Users/zhenqiang.yan/WorkSpace/engine/yzqlwt-cocos-engine/templates/common/CMakeLists.txt#L16) 在本分支默认将 `CC_USE_GLES3_GPU_MEM_DIAG` 设为 `ON`（[native/CMakeLists.txt](file:///Users/zhenqiang.yan/WorkSpace/engine/yzqlwt-cocos-engine/native/CMakeLists.txt#L22) 未外部传入时默认 `OFF`）。
  - 仅当 `CC_USE_GLES3` 与 `CC_USE_GLES3_GPU_MEM_DIAG` 同时为真时才编译启用；在 Android 上会对引擎主库链接 `-Wl,--wrap=malloc/calloc/realloc/free/memalign/posix_memalign`。
  - **发包注意**：诊断会引入分配 hook、JSONL 写入和每秒 `/proc` 采样开销，**正式发布前请显式传入 `-DCC_USE_GLES3_GPU_MEM_DIAG=OFF`**。
- **符号与设备**：保留未 strip 的 `.so`（`dladdr` + `__cxa_demangle` 在运行时解析函数名）可读性最佳；导出应用私有 JSONL 文件需为可调试包（`run-as`）。确认 `adb devices` 显示设备为 `device`。

启动后可在 logcat 确认诊断是否就绪：

```bash
adb logcat -d -s Cocos:I Cocos:W | grep -F '[GPUMemDiag]'
```

看到 `[GPUMemDiag][START] ... | object labels=... | CPU allocation tracking=on` 和 `JSONL event log opened: ...` 即表示已启用。

---

## 2. 抓取 Perfetto Trace 与运行时采样

### 抓取 Trace

首次使用在电脑端下载 Perfetto 官方脚本：

```bash
curl -LO https://raw.githubusercontent.com/google/perfetto/main/tools/record_android_trace
```

将 `com.example.game` 替换为实际包名，运行后在设定窗口（如 30 秒）内复现加载、切场景或资源释放：

```bash
python3 record_android_trace \
  -o cocos-memory.perfetto-trace \
  -t 30s -b 64mb \
  -a com.example.game \
  sched freq gfx
```

| 参数 | 用途 |
| --- | --- |
| `-o` | 电脑端输出路径（相对路径基于当前工作目录） |
| `-t` / `-b` | 录制时长与缓冲区大小 |
| `-a` | 采集指定游戏进程的 ATrace 打点（`CC_GPU_*` / `CC_CPU_*`） |
| `sched freq gfx` | 补充线程调度、CPU 频率与 Android 图形事件；只看 Cocos 曲线时可省略 |

参考：[Perfetto 官方 Android 录制文档](https://perfetto.dev/docs/quickstart/android-tracing)。

### 运行时控制指令（`debug.cocos.gpumem.stage`）

内存曲线约每秒自动采样一次。需要在关键节点（加载前后、释放后）打时间轴标记、重置基线或导出全量存量快照时，在录制期间另开终端执行 `adb shell setprop debug.cocos.gpumem.stage <指令>`：

| 指令格式 | 行为与输出 | 典型场景 |
| --- | --- | --- |
| `snapshot:<name>` | 导出 GPU 全量存活资源（`LIVE_SNAPSHOT_ITEM`/`SUMMARY`）+ `FRAME_MEM_REPORT` + 完整 `CPU_TOP_REPORT`（含增长榜与存量榜），trace 留下 `CC_GPU_SNAPSHOT_<name>` | 加载前后对比具体泄露资源或分配栈 |
| `cpu_snapshot:<name>` | 跳过 GPU 逐资源清单，仅输出 `FRAME_MEM_REPORT` 与完整 `CPU_TOP_REPORT` | 专注排查 Native / V8 增长，减少 JSONL 体积 |
| `fence:<name>` | 提交 `glFenceSync` + `glFlush` 并等待（超时 2s）GPU 命令完成后采样，输出 `FENCE_CHECKPOINT`、`FRAME_MEM_REPORT` 与 CPU 增长榜，trace 留下 `CC_GPU_FENCE_<name>` | 资源销毁后确认驱动/GPU 是否真正完成回收 |
| `cpu_baseline:<name>` | 重置 CPU 报告对比起点（不写入 GPU 快照事件），logcat 输出 `[GPUMemDiag][CPU_BASELINE]` | 进入目标关卡或压测前清零 CPU delta 基线 |
| `<name>`（普通名） | 仅切换阶段名并记录 `STAGE_CHANGE` 与 `CC_GPU_STAGE_<name>` | 纯粹在时间轴上划分业务阶段 |

**使用约束**：
1. 引擎在 `GLES3Device::present()` 中轮询该属性，游戏必须处于**前台渲染**状态才会生效。
2. 仅当属性值**非空且与上次不同**时才会触发（受 Android 属性限制，总长度不超过 91 字符）；重复测试请更换后缀（如 `snapshot:after_load_1`、`snapshot:after_load_2`）。

示例（加载前后对比）：

```bash
adb shell setprop debug.cocos.gpumem.stage snapshot:before_load
# 在游戏里触发加载并等待完成
adb shell setprop debug.cocos.gpumem.stage snapshot:after_load
# 释放资源并等待一两帧后检查 GPU 同步后状态
adb shell setprop debug.cocos.gpumem.stage fence:after_unload
```

---

## 3. 在 Perfetto 里锁定异常时间段

将生成的 `.perfetto-trace` 拖入 [Perfetto UI](https://ui.perfetto.dev/)，展开游戏进程后搜索 `CC_GPU_` 或 `CC_CPU_`，缩放到加载与释放阶段，先记下基线，再对比峰值和释放后回落值。

| 曲线或标记 | 含义与排查读法 |
| --- | --- |
| `CC_GPU_Logical_Total_B` | GLES3 逻辑总量（纹理 + Renderbuffer + Buffer）。配合 `CC_GPU_Texture_Logical_B`、`CC_GPU_Renderbuffer_Logical_B`、`CC_GPU_Buffer_Logical_B` 及 `CC_GPU_Live_*` 数量曲线判断增长类别 |
| `CC_GPU_Swapchain_EstSurface_B` / `CC_CPU_GfxTransfer_B` | Swapchain 估算表面字节数 / 无 GL 句柄的 CPU 中转缓冲（两者不计入 `CC_GPU_Logical_Total_B`） |
| `CC_GPU_HGSL_Mapped_B` / `CC_GPU_HGSL_Kernel_B` | Qualcomm HGSL 驱动映射与内核分配指标，可用性取决于设备节点权限 |
| `CC_CPU_RssAnon_KB` / `CC_CPU_VmRSS_KB` | 进程匿名 RSS 与总 RSS（注意单位为 KiB） |
| `CC_CPU_NativeHookedLive_B` | 分配 hook 捕获到的存活字节数（含引擎/C++ 分配，不含诊断自身元数据），与 `CC_CPU_RssAnon_KB` 对照 |
| `CC_CPU_V8HeapUsed_B` / `CC_CPU_V8External_B` | V8 JS 堆已用量与外部内存；取得有效 V8 统计后输出 |
| `CC_GPU_SNAPSHOT_` / `CC_GPU_STAGE_` / `CC_GPU_FENCE_` | 手动触发的快照、阶段切换与 GPU fence 检查点（`CC_GPU_FrameAcquire` 为每帧打点） |
| `CC_GPU_Dropped_Events` | 若持续增长，表示 JSONL 写入失败或日志丢事件，需检查路径权限 |

---

## 4. 用 logcat 快速分类，用 JSONL 精确定位

### 实时观察 logcat

```bash
adb logcat -v threadtime -s Cocos:I Cocos:W | grep -F '[GPUMemDiag]'
```

同一运行中用 `frame` 和 `stage` 对齐各条日志。`GPU` / `PROCESS` 约每秒输出一次，`change=` 为相对**上一条同类报告**的变化量（`n/a` 表示该指标或比较基准不可用）。

| 标签 | 内容与阅读要点 |
| --- | --- |
| `START` | 启动时输出一次：GL 厂商/渲染器、`GL_KHR_debug` / `glObjectLabel` 状态、CPU hook 是否开启 |
| `GPU` | GLES3 逻辑估算总量与增量，按纹理、Renderbuffer、Buffer 拆分，并提示 `unknown storages` 数 |
| `PROCESS` | 进程总 `RSS`、匿名 `RSS`、HGSL 映射/内核分配与 `gralloc` 映射 |
| `RESOURCE` | 周期采样期间的资源 `ALLOC`/`REALLOC`/`DELETE` 摘要（含可读名、UUID、GL 句柄和规格）。每次周期报告最多显示 **20 条**，超出部分计入 JSONL 的 `resource_details_dropped` |
| `CPU` / `CPU_TOP` | Native Heap、`tracked live`、未覆盖差值（`heap minus tracked`）和诊断元数据开销。`CPU_TOP` 在 logcat 展示增长榜和存量榜各前 **5 条**（含 `tag` 与调用栈）。**注意**：除首帧 `INIT_BASELINE` 和手动 `snapshot:`/`cpu_snapshot:`/`fence:` 外，仅当周期采样中 `|RssAnon 变化| >= 256 KiB` 或 `|tracked live 变化| >= 512 KiB` 时才会自动输出；存量榜仅在全量 dump（`INIT_BASELINE`、快照或 `|RssAnon 变化| >= 1024 KiB`）时输出 |
| `V8` | JS 堆已用量、容量、物理量、外部内存与 `malloced`；未采集到时显示 `heap statistics unavailable` |
| `SNAPSHOT` / `FENCE` / `STAGE` / `CPU_BASELINE` | 对应属性指令的回执，其中 `FENCE` 会给出 fence 等待状态（`complete` / `timed out` 等）及耗时 |

### 导出并分析 JSONL

日志打开时会按顺序尝试 `<writablePath>/gpu_mem_diag/`、`/data/data/<pkg>/files/gpu_mem_diag/`，若均不可写则回退至 `/data/local/tmp/gpu_mem_diag/`。在 logcat 中搜索 `JSONL event log opened` 获取实际路径后导出：

```bash
# 可调试包从应用私有目录导出
adb exec-out run-as com.example.game cat '/actual/path/gles3_events_RUN_ID.jsonl' > mem-events.jsonl

# 若回退到了 /data/local/tmp，可直接 pull
adb pull /data/local/tmp/gpu_mem_diag/gles3_events_RUN_ID.jsonl mem-events.jsonl
```

**分析方法**：
- **对齐会话**：先按 `run_id`、`stage`、`frame`、`event_seq` 过滤，避免混用多次运行数据。
- **看宏观趋势（`FRAME_MEM_REPORT`）**：关注 `totals`（`gpu_logical_total_b`、`tex_b`、`rb_b`、`buf_b`、`cpu_transfer_b`、`swapchain_est_b`）及 `logical_delta_b`、`rss_anon_kb`、`hgsl_mapped_b`、`hgsl_kernel_b`、`hooked_live_b`、`v8_heap_used_b`。
- **对比前后资源存量（`LIVE_SNAPSHOT_ITEM`）**：抽取两次 `snapshot:` 阶段的 `LIVE_SNAPSHOT_ITEM`，按 `obj_type` + `typed_id` 关联同一 GFX 对象，结合 `obj_gen`、`storage_gen` 区分对象复用与存储重建，关注 `logical_bytes`、`name`（自动解析 bundle `cc.config.json` 映射的资源路径）、`category`、`uuid` 与 `spec`。`LIVE_SNAPSHOT_SUMMARY` 会额外列出前 10 个未打标（`untagged`）的大体积 GPU 资源。
- **排查释放延迟或漏删**：结合 `ASSET_RELEASE`（上层资源释放请求）、`GFX_DESTROY_REQUEST`（GFX 对象销毁请求）与 `GL_DELETE_SUBMIT`（实际提交 `glDelete*`）的时间差，检查是否存在引擎层已释放但 GL 资源滞留。
- **定位 Native 分配源（`CPU_TOP_REPORT`）**：`top_deltas` 最多保留 **25 条**正增长栈（相对上次 `CPU_TOP_REPORT` 或 `cpu_baseline:`），`top_live` 最多保留 **20 条**高存量栈。重点看 `delta_b`、`live_b`、`cnt`、`peak_b`、`tag` 和 `stack`；若 `unhooked_native_b`（`native_heap_b - hooked_live_b`）显著升高，说明增长来自未被 `--wrap` 拦截的第三方独立 `.so` 或直接 `mmap`/系统分配。
- **排查异常分配**：搜索 `STORAGE_FAILED`（及 `unknown_storages`）、`FBO_INCOMPLETE`、`FBO_IMPLICIT_MSAA_ATTACHMENT`（隐式 MSAA 附件由驱动内部分配，`driver_storage_bytes` 为 `null`）。

> 引擎已在纹理、Mesh/SubMesh、2D Batch、字体、Skinning、Pipeline UBO、Custom Pipeline 和 RenderWindow 等关键路径植入作用域标记（如 `asset_texture`、`asset_mesh`、`ui_batch`、`font_ttf`、`render_window` 等），同时关联到 GPU 资源的 `category` 和 CPU 分配的 `tag`。

---

## 5. 指标口径与真机验证范围

- **逻辑估算 vs 物理驻留**：`CC_GPU_*_Logical_B` 根据纹理格式（含 ASTC/ETC2/PVRTC 压缩格式）、mipmap、尺寸或 buffer 大小计算，反映引擎请求的逻辑空间；驱动实际物理页、对齐填充、隐式 MSAA 附件以及异步回收延迟，需结合 `CC_GPU_HGSL_*`、`CC_CPU_VmRSS_KB` 与 `fence:` 结果综合判断。
- **CPU Hook 边界**：基于链接器 `--wrap` 的 hook 覆盖链接到引擎主 `.so` 的标准堆分配路径，统计值已排除诊断器自身 `mmap` 的元数据开销（记录在 `diag_meta_b`）；独立动态库内部的分配或直接 `mmap` 反映在 `RssAnon` / `unhooked_native_b` 中。
- **单位约定**：logcat 人类可读输出会自动换算 `B` / `KiB` / `MiB`；JSONL 与 Perfetto Counter 严格以字段/名称后缀 `_b`/`_B`（字节）和 `_kb`/`_KB`（KiB）区分。

**真机验证范围**：Android arm64 独立 GLES3 测试已验证捕获阶段、快照与 fence 标记，以及 1536 B GPU Buffer 与约 2 MiB CPU 分配的变化；完整游戏复杂场景与 V8 实际堆曲线仍待进一步真机验证。
