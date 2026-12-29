# example_soem

这是一个基于 C 和 SOEM 的最小 EtherCAT 电机控制示例，用于通过 EtherCAT 网关发送 Encos
电机 CAN 报文。

## 构建

```bash
git submodule update --init external/SOEM
cmake -S . -B build
cmake --build build
ctest --test-dir build --output-on-failure
```

## 运行权限

**启动前检查接线和目标槽位。** 默认配置会将动态 8CAN 的每路设为 10 槽，包括此前已关闭的通道。
电机命令和 IMU 监控共用启动配置。需要保留关闭通道时先按下文修改 `adapterConfigs` 并重新编译。

可以使用 root 运行：

```bash
sudo ./build/example_soem_demo eth0 spd 0 2 0 11 2 1.0 2.0 1
```

也可以给 demo 二进制授予 raw socket 权限：

```bash
sudo setcap cap_net_raw,cap_net_admin+ep ./build/example_soem_demo
./build/example_soem_demo eth0 spd 0 2 0 11 2 1.0 2.0 1
```

## 编号规则

所有对外输入编号都从 0 开始：

- `slaveId`：SOEM 从站顺序减一
- `busId`：网关内部总线编号
- `slot`：该总线内的 PDO 电机槽位编号

SOEM 原始从站号为 `slaveId + 1`。

## 支持的 PDO 网关格式

EtherCAT 层优先按 Vendor ID `0x0000FFEA` 和 Product Code `0x00000002` 识别 8CAN，再读取双向 PDO 映射。其余设备沿用原有固定格式检测。

- 新版 2CAN 收发各 `84` 字节，每路 3 个经典 CAN 槽位，起始偏移为 0 和 42
- 旧版 2CAN 收发各 `86` 字节，每路 3 个经典 CAN 槽位，起始偏移为 2 和 44
- `336` 字节：CAN FD，3 路 bus，每路 8 个槽位
- `420` 字节：CAN FD，3 路 bus，每路 10 个槽位，双向均需为 420 字节
- 固定 8CAN 每路 8 或 10 槽，收发各 896 或 1120 字节
- 动态 8CAN 每路 0～20 槽，单方向字节数为总槽数乘以 14

两种 2CAN 可以混接。新版删除了 `motor_num` 和 `can_ide`，第一个 CAN ID 从字节 0 开始。
每槽 14 字节，`len == 0` 表示空槽。两版均使用 `ec_master_send_packet()` 发送最多 8 字节的报文，不启用 CAN FD 分片。
主站通过 `ec_identify_pdo_layout_sizes()` 检查双向长度，长度不一致的 2CAN 从站不分配总线。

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
- 当前布局符合目标时跳过槽位写入。需要修改时，主站在 PRE-OP 更新映射计数及分配表，回读失败或写入出错时尝试回滚并中止启动。网关重启后 RAM 中的自定义映射会恢复为默认布局。

SOEM 用 `ecx_config_map_group()` 建立过程数据映射，单站最多 160 槽、每方向 2240 字节。
SOEM 按从站能力选择 LRW 或分开读写，并按需分段。槽位可跨数据报边界，应用只需按连续的 PDO 偏移访问。
多站布局超出 SOEM 帧缓冲数量，或从站禁止 LRW 且首条 LRD 容不下追加的时钟数据报时，初始化失败。

### 发送与接收完整 CAN FD 帧

8CAN 单路槽数少于整帧所需槽数时，允许跨相邻两拍发送。首拍等到该路全部槽空闲，
下一拍从槽 0 开始保留尾片所需的槽，向保留槽提交电机命令会返回 false。
例如 64 字节需要 8 槽，每路 4 槽可分两拍传输，只有 3 槽则直接拒绝入队。
尾片满两个周期即丢弃并报告。通信中断时清理待发分片。

所有 CAN FD 布局共用同一种分片格式。每槽 14 字节，包括 4 字节小端 CAN ID、
1 字节 FRAME、1 字节整帧长度和 8 字节数据。FRAME 的 bit0～3 分别表示 EXT、
FD、BRS、RTR。超过 8 字节时设置 bit4，并在 bit5～7 填入从 0 开始的分片索引。
例如标准 FD+BRS 的 20 字节帧使用三个槽，FRAME 为 `0x16/0x36/0x56`，
三个槽的长度字段均为 20，末槽的后 4 个数据字节填零。

`ec_master_send_can_frame()` 将完整的 `EcCanFrame` 提交给主站队列，支持
1～64 字节。调用时只设置低四位标志。每路按提交顺序发送，优先在同一 PDO 中使用连续槽。
仅本周期连续空槽不足时，队首帧与该路后续报文一起顺延。主站队列最多存放
64 帧，返回成功表示已入队。原有 `ec_master_send_packet()` 仍使用指定电机槽位
提交最多 8 字节的报文。两种发送接口混用时，队列使用固定电机槽之外的连续空槽。

`ec_master_cycle_with_can_handler()` 接收 CAN FD 布局上的完整帧，并将从站编号、
总线编号和包括 FD、BRS 在内的报文标志传给回调。应用需传入实际使用的循环周期
（微秒）。分片 0 开始重组，同键分片可在当前和下一 PDO 集齐，最长等待两倍周期。
收到坏 WKC 或离开 OP 时丢弃尚未完成的重组。原有 `ec_master_cycle()` 使用
1 ms 周期，继续处理短电机、IMU 和电池报文。

## Demo 用法

正常运行时，示例不自动打印布局、电机反馈、参数回复、IMU 数据或周期状态。
`get-param` 仍会发送请求，`imu-monitor` 仍会更新 IMU 状态。需要显示或保存数据时，
请在应用层自行实现。CAN FD 布局可通过 `ec_master_cycle_with_can_handler()` 获取完整报文。
回调在周期线程中同步执行，报文指针仅在回调期间有效。请复制所需数据，在周期线程外格式化和输出。

```text
example_soem_demo <ifname> <op> <slaveId> <busId> <slot> <motorId> <model> [--eff] [--canfd] [--flag <value>] [args...]
```

默认发送 classic CAN 标准帧，即 `eff=0 canfd=0`，对应 `flag=0x00`。如果电机信息里
`eff=1`，在 `model` 后添加 `--eff`；如果 `canfd=1`，添加 `--canfd`。也可以用
`--flag 0x06` 直接指定底层 `MotorConfig.flag`。

示例：

```bash
sudo ./build/example_soem_demo eth0 spd 0 2 0 11 2 1.0 2.0 1
sudo ./build/example_soem_demo eth0 pos 0 2 0 11 2 0.5 2.0 3.0 1
sudo ./build/example_soem_demo eth0 get-param 0 2 0 11 2 5
sudo ./build/example_soem_demo eth0 spd 0 2 0 11 2 --canfd 1.0 2.0 1
```

### IMU 监控

示例支持只接收 IMU 数据，运行期间不发送电机或电池控制报文。

```bash
sudo ./build/example_soem_demo eth0 imu-monitor <slaveId> <busId> [imuIndex]
```

`imuIndex` 默认为 `0`，有效范围为 `0` 到 `9`。可在有效周期后从
`master.external_devices[slaveId][busId].imus[imuIndex]` 读取加速度、角速度、欧拉角和四元数。

demo 以 1 ms 周期运行 5000 次收发循环。正式应用应替换为自己的实时循环。

`model` 是 `include/example_soem/motor_layer.h` 中 `MotorModel` 枚举的数值。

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

含 8CAN 的网络首次出现无效 WKC 即暂停业务。主站诊断 OP 和响应站数，若从站退出 OP、
站数变化或连续 20 次 WKC 异常，则重建整网映射，按启动参数重新确认槽数和 CAN 时序。
重建失败后每隔 500 ms 重试，恢复过程可能阻塞周期调用。健康 OP、WKC 有效且
`docheckstate` 未置位时不会主动轮询 AL 状态。重新发现时若从站身份或位置不匹配，
主站会阻止业务发送。更换板卡后请先核对接线和配置，再关闭并重新打开主站。

不含 8CAN 时沿用逐站恢复。正常运行的每 100 周期统计窗口累计 20 次坏 WKC 后降级，
检测到从站离开 OP 时立即降级。

含 8CAN 的网络在主站打开后单独等待首次就绪，按单调时钟检查 30 秒启动超时，
就绪后再执行 5000 个演示周期。此超时不包括主站打开过程，也不会打断正在执行的主站调用。
电机模式只提交一次命令。若 8CAN 命令所在周期失败，程序报错退出，不自动重发。
应用需要持续控制时，应在恢复就绪后提交新的业务命令。
恢复测试使用模拟主站接口，真实网线拔插恢复仍需上机验证。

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

SOEM 在确认 SAFE_OP 后、首次过程数据发送及 OP 请求之前同步写入 SDO。
任一写入失败，初始化立即失败并关闭连接。应用层 PDO 循环启动前已完成配置。
包含 8CAN 的网络整网重建时会重新应用启动配置。

## 离线验证

运行上文的 CTest 命令即可验证模拟 SDO 读写、双向映射校验、配置回滚和时序参数检查。
Demo 启动测试用 420 字节的稀疏 8CAN 布局验证物理 CAN2 第 20 槽可访问，
并检查电机和 IMU 拒绝已关闭的 CAN1。实际通信与固件参数生效仍需硬件验证。

`example_soem_mapping_tests` 在网卡收发层模拟从站，实际调用 SOEM 的映射和收发函数。
下表是单站、允许 LRW、未启用 DC 的模拟结果，包含 1 字节邮箱状态。

| 每路槽数 | 每方向 PDO 字节数 | LRW 数据报数 | WKC |
| ---: | ---: | ---: | ---: |
| 4 | 448 | 1 | 3 |
| 6 | 672 | 1 | 3 |
| 10 | 1120 | 2 | 3 |
| 20 | 2240 | 4 | 7 |

该测试还会核对跨数据报槽位、相同 Revision 的新旧 8CAN 混接、
仅启用 CAN7 的网关与 2CAN、3CAN 混接，以及断线后重新应用启动配置。
