# example_igh

这是一个基于 C 和 IgH EtherCAT Master 的最小 EtherCAT 电机控制示例，用于通过
EtherCAT 网关发送 Encos 电机 CAN 报文。

## 依赖

本示例使用 IgH EtherCAT Master 1.6 的用户态接口。目标系统需要安装并启动主站，并提供：

- `ecrt.h`
- `libethercat`
- `/dev/EtherCAT0` 或对应 master index 的设备节点

可以用以下命令快速检查本机开发文件：

```bash
pkg-config --cflags --libs libethercat
```

### 8 路 EC 转 CAN 的 IgH 配置要求

使用 8CAN 前先确认 IgH 内核主站可以读取完整的 SII。如果读不到 SM2 或 SM3，
检查主站源码 `master/globals.h` 中的 `EC_MAX_SII_SIZE`，建议至少设为 16384。

```c
#define EC_MAX_SII_SIZE 16384
```

修改后须重新编译、安装 IgH 主站及内核模块，并停止后重新启动 IgH 服务，
确保加载的是修改后的模块。仅重新编译本示例不会改变该限制。

## 构建

```bash
cmake -S . -B build
cmake --build build
ctest --test-dir build --output-on-failure
```

## 运行

**启动前检查接线和目标槽位。** 默认配置会将动态 8CAN 的每路设为 10 槽，包括此前已关闭的通道。
电机命令和 IMU 监控共用启动配置。需要保留关闭通道时先按下文修改 `adapterConfigs` 并重新编译。

`example_igh_demo` 的第一个参数是 IgH master index，不是网卡名。例如 `0` 对应
`/dev/EtherCAT0`。

```bash
sudo ./build/example_igh_demo 0 spd 0 2 0 11 2 1.0 2.0 1
```

如果不使用 root，请确保当前用户有 `/dev/EtherCAT0` 的读写权限。

## DC 同步与周期线程优先级

默认使用 SM 同步、1000 µs 周期，并沿用启动线程的调度策略。全局选项放在主站编号和操作名之间，电机命令和 IMU 监控均可使用。例如以 1 ms 周期、零偏移启动 DC 监控：

```bash
sudo ./build/example_igh_demo 0 --sync dc imu-monitor 0 0
```

| 全局选项 | 行为 |
| --- | --- |
| `--sync sm\|dc` | DC 为所有已识别的网关配置单 SYNC0（AssignActivate 为 `0x0300`），选第一个网关作参考时钟。各网关固件均须支持该模式。 |
| `--period-us N` | 仅用于 DC。主站发送间隔、demo 唤醒周期和 SYNC0 共用此值。传入正整数，换算为纳秒须能放入 32 位无符号整数。在 `long` 为 32 位的平台上，demo 最多接受 1147483 µs。实际可用范围取决于网关固件。 |
| `--sync0-shift-ns N` | 仅用于 DC，默认 0。有符号 32 位纳秒数，绝对值小于一个周期。正值推迟 SYNC0 相位。 |
| `--rt-priority N` | 仅用于 DC，默认给周期线程设置 `SCHED_FIFO 80`。1～99 指定 FIFO 优先级，0 沿用当前调度策略。 |

8CAN 使用 DC 时，应给 PDO 到达与 SYNC0 触发留出间隔。1 ms 周期可先用
`--sync dc --period-us 1000 --sync0-shift-ns 500000` 在台架验证。
零偏移时，发送时刻靠近 SYNC0 边界可能导致反馈不完整，即使域 WKC 正常也要核对实际反馈。
不同布局、主站调度及接线下请重新验证。程序保持默认偏移 0，不会自动改动用户传入的相位。

启动时若请求 FIFO 失败，demo 会关闭主站并在首次业务发送前退出，打印系统错误和 `RLIMIT_RTPRIO`。可用 `ulimit -r` 核对启动环境的实时优先级上限；systemd 服务使用 `LimitRTPRIO`，也可由部署环境授予 `CAP_SYS_NICE`。普通调度联调可显式使用 `--sync dc --rt-priority 0`。

集成到 C 应用时，`ec_master_open_with_configs()` 的第 5 个参数传同步配置，传 `NULL` 使用默认 SM 模式。调用方负责设置实际执行 `ec_master_cycle()` 的线程优先级并按周期唤醒。以下选项选择 2 ms 周期、SYNC0 相位提前 50 µs：

```c
EcMaster master;
const EcMasterOptions options = {
    .sync_mode = EC_SYNC_DC,
    .cycle_period_us = 2000,
    .sync0_shift_ns = -50000,
};
if (!ec_master_open_with_configs(&master, "0", NULL, 0, &options)) {
    return 1;
}
```

每个 DC 周期以单调时钟更新 application time，并在发包前同步参考时钟和从站时钟。时钟调用失败会丢弃待发命令并交换空 PDO；继续调用 cycle，直至同步调用恢复、从站 OP 且 WKC 完整，再提交新命令。

在上述 1 ms 监控示例运行期间，可在另一终端核对实际调度和从站寄存器。将 `<PID>` 替换为 demo 进程号，将 `-p 0` 替换为待查网关的位置：

```bash
chrt -p <PID>                              # SCHED_FIFO，优先级 80
ethercat slaves                            # 各已配置网关应处于 OP
ethercat domains                           # 实际 WKC 等于期望值，且大于零
ethercat reg_read -p 0 -t uint16 0x0980    # 0x0300
ethercat reg_read -p 0 -t uint32 0x09a0    # 1000000 ns
```

## 编号规则

所有对外输入编号都从 0 开始：

- `masterIndex`：IgH master index，例如 `0` 表示 `/dev/EtherCAT0`
- `slaveId`：IgH slave position
- `busId`：网关内部总线编号
- `slot`：该总线内的 PDO 电机槽位编号

## 支持的 PDO 网关格式

EtherCAT 层优先按 Vendor ID `0x0000FFEA` 和 Product Code `0x00000002` 识别 8CAN，再读取双向 PDO 映射。其余设备沿用原有固定格式检测。

- `86` 字节：classic CAN，2 路 bus，每路 3 个槽位
- `336` 字节：CAN FD，3 路 bus，每路 8 个槽位
- `420` 字节：CAN FD，3 路 bus，每路 10 个槽位，双向必须均为 420 字节
- 固定 8CAN 每路 8 或 10 槽，收发各 896 或 1120 字节
- 动态 8CAN 每路 0～20 槽，单方向字节数为总槽数乘以 14

420 字节布局按从站 SII 报告的输入和输出同步管理器注册。每个方向的三路总线
分别从字节偏移 0、140、280 开始。

### 启动时配置 8CAN 槽位

在 `examples/main.c` 中按接线填写 `adapterConfigs`，将 `enableAdapterConfig` 设为 `true` 后重新编译。
命令行的 `slot` 用于选择该路内的发送位置。配置总槽数请使用表中的 `slots`。
下例只设置从站 0 的槽位，保留 CAN 位时序。

```c
const EcAdapterConfig adapterConfigs[] = {
    {.slave_id = 0, .bus_id = 0, .slots = 6},
    {.slave_id = 0, .bus_id = 1, .has_slots = true, .slots = 0},
    {.slave_id = 0, .bus_id = 2, .slots = 20},
};
```

该站的目标布局为 `[6, 0, 20, 10, 10, 10, 10, 10]`，每方向共 1064 字节。
CAN0 占前 84 字节，CAN1 不占空间，CAN2 仍用 `busId=2`，槽号范围为 0～19。
CAN2 的第 0 槽从偏移 84 开始，第 19 槽从偏移 350 开始。
通过 `ec_bus_slots(layout, bus_id)` 读取该物理通道的槽数，非均匀布局的 `slots_per_bus` 为 0。
`ec_validate_target()` 按物理通道和槽号校验，电机命令和 IMU 监控都会拒绝已关闭的通道。

- 每个 `(slave_id, bus_id)` 只写一项。槽数 1～20 直接填 `.slots`，关闭通道须同时写 `.has_slots = true` 和 `.slots = 0`，以区分 C 结构体中未指定的零值。每站至少启用一路。
- `ec_master_open_with_configs()` 为每个动态网关独立生成目标。未指定槽数的通道使用 10 槽，固定网关沿用固件槽数且仅接受相同值。更改配置需关闭并重新打开主站。
- 主站读取 `0x1C12` 和 `0x1C13` 实际引用的映射并校验两方向的通道、字段和槽数。即使两个布局都是 1120 字节，也会区分每路 10 槽和隔路 20 槽。
- 当前布局符合目标时，示例跳过应用层槽位写入。需要修改时，主站在 PRE-OP 更新映射计数及分配表，回读失败或写入出错时尝试回滚并中止启动。网关重启后 RAM 中的自定义映射会恢复为默认布局。

示例使用原生 IgH 接口。应用层跳过写入时，IgH 内核主站仍可能在 PRE-OP 重放 PDO 映射。
若配置中断或从站报告 `0x0025`，请在 PRE-OP 核对双向分配表及映射计数。
示例只在从站进入 OP、域 WKC 完整且映射复核通过后放行业务报文。

本示例按 IgH 单个 FMMU 1486 字节的限制校验每个网关。单站最多配置 106 槽（1484 字节），
107 槽（1498 字节）及以上会中止启动。若找不到 SM2、SM3，请核对上文的 SII 读取上限。

SM 和 DC 使用相同的槽位配置。DC 的周期、SYNC0 偏移和线程优先级仍由全局选项指定。

8CAN 的电机报文先暂存在主站内。每拍接收并处理上一次的域数据后，才把本拍报文写入输出区，
避免 LRW 回包覆盖待发命令。未指定的槽位写零，发生映射异常或链路中断时清空待发数据。
完整的 SDO 映射读取会增加打开主站的耗时，请等首次就绪后再发送。

### 发送与接收完整 CAN FD 帧

8CAN 单路槽数少于整帧所需槽数时，允许跨相邻两拍发送。首拍等到该路全部槽空闲，
下一拍从槽 0 开始保留尾片所需的槽，向保留槽提交电机命令会返回 false。
例如 64 字节需要 8 槽，每路 4 槽可分两拍传输，只有 3 槽则直接拒绝入队。
尾片满两个周期即丢弃并报告。通信中断时清理待发分片。

所有 CAN FD 布局使用 14 字节槽，每槽仍有 8 字节数据区。最多 64 字节的帧按
顺序占用相邻槽，槽头保存小端 CAN ID、帧标志和整帧字节数。长帧的 `FRAME`
位 4 为分片标志，位 5～7 为分片索引。电机命令的指定槽位和 8 字节载荷格式保持原样。

`ec_master_send_can_frame()` 优先在同一 PDO 中发送完整帧。周期发送时先保留电机命令指定的槽位，再
按总线的提交顺序放入原始 CAN 帧。队首一帧所需的连续空间不足时，该帧及同路的
后续帧等到后续 PDO。`ec_master_cycle_with_can_handler()` 接收、重组并交付完整帧，
调用时传入实际周期，单位是微秒。`ec_master_cycle()` 使用初始化周期，默认为 1000 µs。DC 模式要求回调接口的周期与初始化值一致。

```c
static void on_can_frame(uint16_t slave_id, uint16_t bus_id,
                         const EcCanFrame* frame, void* user_data) {
    if (slave_id == 0 && bus_id == 0) {
        EcCanFrame* latest = user_data;
        *latest = *frame;
    }
}

/* 主站就绪后提交一帧 20 字节的标准 FD+BRS 报文。 */
const EcCanFrame frame = {.id = 0x123, .frame_flags = 0x06, .len = 20, .data = {1, 2, 3}};
bool queued = ec_master_send_can_frame(&master, 0, 0, &frame);
EcCanFrame latest = {0};
bool ready = ec_master_cycle_with_can_handler(&master, 1000, on_can_frame, &latest);
```

重组按从站、总线、CAN ID、基本帧标志与整帧长度识别。同一组仅保留至下一份有效
PDO，且自首片起满两倍周期即过期。遇到坏 WKC、从站离开 OP 或重连时，未完成的
接收组会被清除。此线格式没有帧序号，无法识别所有同键的新旧分片混合。


## Demo 用法

正常运行时，示例不自动打印布局、电机反馈、参数回复、IMU 数据或周期状态。
`get-param` 仍会发送请求，`imu-monitor` 仍会更新 IMU 状态。需要显示或保存数据时，
请在应用层自行实现。CAN FD 布局可通过 `ec_master_cycle_with_can_handler()` 获取完整报文。
回调在周期线程中同步执行，报文指针仅在回调期间有效。请复制所需数据，在周期线程外格式化和输出。

```text
example_igh_demo <masterIndex> [全局选项] <op> <slaveId> <busId> <slot> <motorId> <model> [--eff] [--canfd] [--flag <value>] [args...]
```

默认发送 classic CAN 标准帧，即 `eff=0 canfd=0`，对应 `flag=0x00`。如果电机信息里
`eff=1`，在 `model` 后添加 `--eff`；如果 `canfd=1`，添加 `--canfd`。也可以用
`--flag 0x06` 直接指定底层 `MotorConfig.flag`。

示例：

```bash
sudo ./build/example_igh_demo 0 spd 0 2 0 11 2 1.0 2.0 1
sudo ./build/example_igh_demo 0 pos 0 2 0 11 2 0.5 2.0 3.0 1
sudo ./build/example_igh_demo 0 get-param 0 2 0 11 2 5
sudo ./build/example_igh_demo 0 spd 0 2 0 11 2 --canfd 1.0 2.0 1
```

### IMU 监控

示例支持只接收 IMU 数据，运行期间不发送电机或电池控制报文。

```bash
sudo ./build/example_igh_demo 0 imu-monitor <slaveId> <busId> [imuIndex]
```

`imuIndex` 默认为 `0`，有效范围为 `0` 到 `9`。可在有效周期后从
`master.external_devices[slaveId][busId].imus[imuIndex]` 读取加速度、角速度、欧拉角和四元数。

demo 执行 5000 次实际交换，默认周期 1 ms。启动、监控和电机命令都按单调时钟的固定节点调用
`ec_master_cycle()`。进入交换前允许迟到 `min(周期 / 10, 100 µs)`，含边界。超出容差就跳过过期节点，
保留原相位和已准备的命令，不补发。若连续跨过多个节点，仍可使用容差内最近的一拍。
若是定时等待晚醒导致跳拍，且剩余时间足够，下一次等待先在目标前两倍容差处唤醒，
再等到原节点。两段都使用绝对时间休眠，只有正式节点可以发包。
例如 1 ms 周期下，1.100 ms 可以执行第 1 拍，1.101 ms 则等到 2 ms。
调度约束针对交换入口。IgH 在收包、处理和回调后才发送，实际发包时间还受这些耗时影响。

短暂中断后继续交换并允许恢复。电机命令不会重发，演示结束时若最后一次交换未通过 OP 和 WKC 检查，
监控和电机模式均返回非零状态。

`model` 是 `include/example_igh/motor_layer.h` 中 `MotorModel` 枚举的数值。

## 检查

代码变更后运行：

```bash
bash scripts/run_clang_format.sh --check
bash scripts/run_clang_tidy.sh build
```

## 断联自动恢复

断联后继续调用 `ec_master_cycle()`。返回 `false` 表示本周期没有有效业务数据。
恢复期间丢弃待发报文和未完成的分片，清除缓存外设状态，`ec_master_send_packet()` 拒绝新命令。
只有主站重新确认 OP、WKC 和 8CAN 映射有效后才恢复业务。

IgH 保持主站激活并持续收发，由内核主站状态机重新应用映射。主站检查链路、从站数量、
已配置从站的 OP 状态和完整且非零的域 WKC。含 8CAN 时还会在 OP 后异步复核映射。
等待期间保持空输出，应用应继续驱动周期循环。

含 8CAN 的网络在主站打开后单独等待首次就绪，按单调时钟检查 30 秒启动超时，
就绪后再执行 5000 个演示周期。此超时不包括主站打开过程，也不会打断正在执行的主站调用。
电机模式只提交一次命令。若 8CAN 命令所在周期失败，程序报错退出，不自动重发。
应用需要持续控制时，应在恢复就绪后提交新的业务命令。
恢复测试使用模拟主站接口，真实网线拔插恢复仍需上机验证。

IgH 的 OP 检查逐个读取已配置从站的状态，未支持的从站不参与 OP 判定，以兼容混接拓扑。

## 通过 SDO 配置 CAN 时序（v4 网关）

仅需要调整时序时，省略槽位字段。需要同时设置槽位和时序时，写在同一项内。
例如将 `examples/main.c` 中的 `adapterConfigs` 改成下表，再启用 `enableAdapterConfig` 并重新编译。

```c
const EcAdapterConfig adapterConfigs[] = {
    {.slave_id = 0, .bus_id = 0, .slots = 6, .bitrate = 1000000, .dbitrate = 5000000,
     .sample_point = 0.75, .dsample_point = 0.875},
    {.slave_id = 0, .bus_id = 1, .bitrate = 500000, .dbitrate = 2000000,
     .sample_point = 0.80, .dsample_point = 0.875},
};
```

波特率单位为 bit/s，采样点为 (0, 1) 内的小数，写入前四舍五入为千分比整数。
时序参数须四项全填或全部省略。关闭的通道不能配置时序。仅设置槽位不会下发 CAN 时序 SDO。
旧固件若不支持时序对象，应省略四项时序参数。省略这些参数会保留当前时序。

初始化时，`ec_master_configure_adapters()` 先校验整组配置及目标通道，再依次写入 `0x2300 + bus_id` 的子索引 1–4
（仲裁段波特率、数据段波特率、仲裁段采样点、数据段采样点，均为 32 位），
最后写子索引 5（8 位值 1，Apply）。不支持初始化完成后的运行时配置。
时序写入失败时不会回滚已写入的时序参数。应关闭主站并检查错误。

IgH 在 `ecrt_master_activate()` 之前使用 `ecrt_slave_config_sdo32/8()` 注册 SDO，
由主站在进入 SAFE_OP 的过程中下载，且在重新配置从站时按 IgH 流程重放。
注册失败会中止初始化；注册成功不等于从站已接受参数。实际下载被拒绝时应检查
IgH 主站日志。周期循环驱动状态收敛，只有实际观察到 OP 且 WKC 有效后才发送业务报文。

## 离线验证

运行上文的 CTest 命令即可验证模拟 SDO 读写、双向映射校验、配置回滚和时序参数检查。
Demo 启动测试用 420 字节的稀疏 8CAN 布局验证物理 CAN2 第 20 槽可访问，
并检查电机和 IMU 拒绝已关闭的 CAN1。实际通信与固件参数生效仍需硬件验证。
