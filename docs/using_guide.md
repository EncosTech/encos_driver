# EncosDriver 使用指南

## 一、Adapter 插件加载

`EncosDriver` 支持两种构建形态：

- **动态模式**：适配器以动态库形式提供，在运行期按需加载
- **静态模式**：启用的适配器直接编进主库，不再依赖运行期插件目录

### 1.1 插件搜索路径

动态模式下，系统默认从环境变量 `ENCOS_PLUGIN_PATH` 指定的目录查找插件。你也可以在代码中显式设置插件目录：

```cpp
#include <encos/encos_driver.h>

// 设置自定义插件目录
encos::SetPluginPath("/opt/encos/plugins");

// 创建适配器实例
auto* adapter = encos::MakeAdapter("Can", "can0");
```

静态模式下 `SetPluginPath()` 保留接口，但不会影响适配器加载行为。

### 1.2 创建适配器实例

使用 `encos::MakeAdapter()` 创建适配器，参数说明如下：

| 参数 | 说明 | 示例 |
|------|------|------|
| `adapter_type` | 适配器类型名称 | `"Can"`、`"Ethercat"`、`"UsbSerial"` |
| `interface_name` | 网络/通信接口名称 | `"can0"`、`"eth0"`、`"/dev/ttyUSB0"` |
| `logger_name` | （可选）日志记录器名称 | 默认由类型生成，如 `CanAdapter` |
| `log_level` | （可选）日志级别 | 默认为 `encos::LogLevel::Info` |
| `extend` | （可选，第五个参数）JSON 扩展配置；顶层公共参数与 `buses` 按总线覆盖 | `{{"bitrate", 500000}}` |

```cpp
// 创建 CAN 适配器
auto* can_adapter = encos::MakeAdapter("Can", "can0");

// 创建 EtherCAT 适配器，并指定日志级别为 debug
auto* ec_adapter = encos::MakeAdapter("Ethercat", "eth0", "my_ec", encos::LogLevel::Debug);
```

扩展配置示例：`encos::MakeAdapter("Can", "can0", "", encos::LogLevel::Info, {{"bitrate", 500000}})`。具体字段、默认值及已有实例的总线增量更新规则见 [插件指南](plugin.md)。

### 1.3 所有权与删除

Adapter、Bus、Motor、Battery、Imu、Pms、Glove 和外部 Device 均由进程级 `EncosDriverManager` 拥有。
创建及查询接口返回的是非拥有裸指针，调用方不得直接 `delete`，也不得把它们包装进拥有型智能指针。
`DeleteAdapter(adapter)` 会注销接收路由并级联删除其全部 Bus 和设备；删除完成后，相关裸指针全部失效。
如需提前释放子对象，可调用 `DeleteBus`、`DeleteMotor`、`DeleteBattery`、`DeleteImu`、`DeletePms`、`DeleteGlove` 或 `DeleteDevice`。

```cpp
auto* adapter = encos::MakeAdapter("Can", "can0");
auto* bus = adapter->GetBus(0);
auto* motor = bus->GetMotor(1, encos::MotorModel::EC_A4310_P2);

// 使用完成后只删除所有权树的根；不要再访问 bus 和 motor。
if (!encos::DeleteAdapter(adapter)) {
    throw std::runtime_error("adapter 不受管理器管理或已被删除");
}
```

设备状态回调由 Adapter 的接收线程同步调用。回调应只做短小、非阻塞的工作；耗时计算、
文件或网络 I/O 应转交其他线程，以免阻塞同一 Adapter 的后续消息分发。

当前可用的适配器类型包括：

- **Ethercat** — Linux/Windows SOEM EtherCAT 适配器；Windows 支持网卡友好名称或 SOEM/pcap 设备名。
- **EthercatIGH** — IGH 主站 EtherCAT 适配器
- **EthernetUdp** — 使用系统 UDP 连接同类网关，Linux 无需 XDP。切换类型前先销毁同名接口的旧适配器。详见 [EthernetUdp](../plugins/adapter/ethernetUdp/README.md)。
- **Ethernet** — 通过 IPv4/UDP 连接以太网转 CAN 网关的适配器；Linux 使用 AF_XDP、Windows 使用 Winsock UDP，连接串填网卡名（详见 `plugins/adapter/ethernet/README.md`）
- **Can** — Linux SocketCAN 适配器
- **UsbSerial** — Linux/Windows USB 串口适配器，也可在 Emscripten 浏览器中经 Web Serial 使用（建议仅用于临时调试）
- **Slcan** — slcan 虚拟 CAN 设备适配器（如 Canable 等）
- **GsUsb** — Windows WinUSB gs_usb（candleLight 兼容）适配器，支持 CAN FD
- **RelayWs** — 通过 WebSocket relay helper 远程控制电机的适配器（原生与 WASM 均可用）

> 动态模式下，如果插件文件未找到或加载失败，`MakeAdapter` 会抛出 `std::runtime_error`。

### 1.4 直接发送与软同步模式

默认模式下，设备消息会直接交给具体 Adapter；无需调用 `Commit()`。若需要控制一条
Bus 的批次边界，请调用该 Bus 的 `Commit()` 或 `SetSyncMode(true)`：从此以后该 Bus 的
受软同步约束的消息会保留到下一次 `bus->Commit()`，而同一 Adapter 的其他 Bus 继续按各自模式发送。
`bus->SetSyncMode(false)` 会提交本 Bus 已保留的消息并恢复直接发送。

`adapter->Commit()` 与 `adapter->SetSyncMode(bool)` 为兼容接口，等价于对当前所有 Bus
执行相应批量操作，并会成为后续新建 Bus 的默认模式。首次 Commit 不会重新收集此前已经
直接交给具体 Adapter 的普通消息；如需让第一批控制指令受控，应先显式进入同步模式。

电机的 `PVTControl`、`PosControl`、`SpdControl`、`CurControl` 和 `TorControl` 受软同步约束。
IMU 启停、PMS 指令、电机参数读写、初始化、改 ID、复零、`Stop`、`Brake`，以及总线扫描和
ID 管理请求均即时提交，无需等待 commit。Battery、Glove 和自定义 Device 保持原有软同步策略。
即时提交不会隐式 commit 或清空已暂存的控制消息；后续 commit 仍会提交这些控制消息。

普通电机响应/ACK 等待超时为 **200ms**；初始化固件版本探测仍使用 **100ms** 短超时。
这些是主机等待时限，与 `SetCanTimeout` 设置的电机通信看门狗参数不同。
等待反馈的 control 调用仍需要另一个执行路径及时 commit，否则会等待超时。

```cpp
auto* adapter = encos::MakeAdapter("Can", "can0");
auto* bus = adapter->GetBus(0);

// 可以先完成扫描和设备创建；这些管理请求在软同步开启后也会即时提交。
auto motors = bus->ScanMotors();
auto* motor = bus->GetMotor(1, encos::MotorModel::EC_A4310_P2);

// 设备完全就绪后，仅让这条 Bus 进入软同步模式。
bus->SetSyncMode(true);

motor->SpdControl<0>(1.0F, 2.0F);
bus->Commit();
```

`bus->Commit()` 或 `adapter->Commit()` 返回只表示具体 Adapter 已接收这一批消息，不表示
物理 CAN/EtherCAT/串口发送完成，也不表示设备已经执行或返回响应。对于 EtherCAT 和
RelayWs，同一 Bus 的不同同步批次不会被合入同一个底层输出包；不同 Bus 仍可复用可用槽位。
EtherCAT（SOEM 和 IgH）的即时请求到达后直接填入统一待发送帧队列的空槽，不受 commit 代次限制。commit 用对应 Bus 的剩余槽位填入软同步控制消息，容量不足时追加后续帧。同一 Bus 的不同 commit 仍保持批次边界，晚到的即时请求可以填充前序帧的空槽，但不会挤出已占用槽位，也不会将已排好的控制消息移到后续帧。

每次入队后统一检查积压。待发 PDO 超过 4 份时，驱动保留最新一份及其依赖的前一份，并清除失去首片的残片。即时请求、控制消息和已发首片的待发续片都可能被裁剪。发送线程每周期按顺序取出一份 PDO，被裁剪的查询仍会等待到响应超时。混接时若 8CAN 网关需要重新映射，主站会暂停整网发送，清除所有从站的旧 PDO 队列和未完成的分片。

---

## 二、查询 AdapterType 与可用接口

在创建适配器之前，你可以查询系统中可用的适配器类型及其对应的网络接口，便于动态配置或自动生成设备列表。

### 2.1 查询所有可用的适配器类型

```cpp
std::vector<std::string> types = encos::GetAvailableAdapterTypes();
for (const auto& t : types) {
    std::cout << "Available adapter: " << t << std::endl;
}
```

动态模式下，该函数返回当前插件目录中可加载且未隐藏的适配器类型；静态模式下返回注册表中的可见类型。结果按字母顺序排列，`Fake` 默认隐藏。

### 2.2 查询指定适配器的可用接口

```cpp
std::vector<std::string> ifaces = encos::GetAvailableInterface("Can");
for (const auto& iface : ifaces) {
    std::cout << "CAN interface: " << iface << std::endl;
}
```

不同适配器类型返回的接口来源不同：

| 适配器类型 | 接口类型 | 典型示例 |
|-----------|----------|----------|
| `Ethercat` | 有线以太网接口 | `eth0`、`enp3s0` |
| `EthercatIGH` | IGH 主站编号（扫描 `/dev/EtherCAT*`） | `0` |
| `Ethernet` | 有线以太网接口（只填网卡名，在线网关由 UDP 广播发现） | `eth0`、`enx6c1ff7bd2e87` |
| `UsbSerial` / `Slcan` | 串口设备 | `/dev/ttyUSB0`、`COM3` |
| `Can`（仅 Linux） | CAN 总线接口 | `can0`、`vcan0` |

---

## 三、从 Adapter 获取 Bus

`Bus` 表示一条独立的通信总线，负责管理该总线上的电机。根据适配器类型的不同，一个适配器可能管理一条或多条总线。

### 3.1 获取单条总线

对于 CAN、UsbSerial、Slcan 等单一总线适配器，直接调用 `GetBus()`：

```cpp
auto adapter = encos::MakeAdapter("Can", "can0");
auto bus = adapter->GetBus();        // 获取总线索引为 0 的总线
// 或显式指定索引
bus = adapter->GetBus(0);
```

### 3.2 获取多从站/多总线场景下的总线

对于 EtherCAT 等多从站适配器，需要指定从站索引和总线索引：

```cpp
auto adapter = encos::MakeAdapter("Ethercat", "eth0");
auto bus = adapter->GetBus(0, 0);    // 从站 0，总线 0
```

### 3.3 枚举适配器管理的所有总线

```cpp
auto adapter = encos::MakeAdapter("Ethercat", "eth0");
auto buses = adapter->GetBuses();
for (const auto& [idx, bus] : buses) {
    std::cout << "Bus index: " << idx << std::endl;
}
```

`GetBuses()` 返回当前适配器下所有已知总线的快照，方便批量操作。
8CAN 网关保留物理通道号，关闭的通道不会列出。创建适配器时可在 `extend.buses` 下按通道指定槽数。
例如 `{"buses":{"0:0":{"slots":6},"0:1":{"slots":0}}}` 将从站 0 的 CAN0 设为 6 槽并关闭 CAN1。
动态网关的其余通道使用默认 10 槽，即使此前已关闭也会重新启用。每站须保留至少一个启用通道。
旧版固定网关保留固件槽数。详见[8CAN 动态 PDO 槽位](plugin.md#8can-动态-pdo-槽位)。

---

## 四、从 Bus 获取 Motor

`Bus` 提供了多种方式获取电机实例，适用于"已知型号"、"已知参数"和"自动发现"等不同使用场景。

### 4.1 通过已知电机型号创建

当你明确知道电机型号时，可直接传入 `MotorModel` 枚举。库会使用该型号预定义的 PVT 控制范围和电流量程，无需向电机固件查询这些量程。普通电机首次创建时会发送固件版本查询并短暂等待，因此应在默认直接发送模式下完成创建。

```cpp
auto bus = adapter->GetBus(0);
auto motor = bus->GetMotor(1, encos::MotorModel::EC_A4310_P2);

// 直接进行速度控制
motor->SpdControl<0>(1.0f, 2.0f);
```

预定义的电机型号包括 `EC_A4310_P2`、`EC_A8112_P1`、`EC_A10020_P1_6_72V` 等，完整列表见 `include/device/motor/motor_model_generated.h`。

选型时请核对减速比、抱闸和电压。例如，EC-A6408-P2-30.25H 对应 `EC_A6408_P2_30_25H`，带抱闸的 30.25HB 对应 `EC_A6408_P2_30_25HB`。这两款的 72V 版本在枚举名末尾加 `_72V`，速度范围为 ±30 rad/s，普通版为 ±18 rad/s。旧配置仍可使用 `32H` 和 `32HB` 对应的枚举。

`EC_A6416_P2_H` 和 `EC_A6416_P2_H_72V` 均按无抱闸型号处理。升级前若依赖这两个型号的 `HasBrake()` 返回值，请核对实际硬件和抱闸控制逻辑。

### 4.2 通过自定义控制属性创建

如果电机型号不在预定义列表中，或需要手动指定参数范围，可传入 `MotorProperties` 结构：

```cpp
encos::MotorProperties properties;
properties.kp        = {0.0f, 500.0f};
properties.kd        = {0.0f, 5.0f};
properties.position  = {-12.5f, 12.5f};
properties.speed     = {-40.0f, 40.0f};
properties.torque    = {-10.0f, 10.0f};
properties.current   = {-20.0f, 20.0f};
properties.kt        = 0.095f;

auto motor = bus->GetMotor(1, properties);
motor->PVTControl<0>(10.0f, 1.0f, 0.5f, 1.0f, 5.0f);
```

回报帧 1 的位置（16 位）和速度（12 位）分别按该电机 `properties.position` 和 `properties.speed` 的最小、最大值线性解码，单位为 rad 和 rad/s。电流（12 位）按 `properties.current.min/max` 解码，支持非对称范围。`SetCurrentRange()` 已弃用，兼容调用会将本地电流范围设为 `{-range, range}`，建议改用 `SetProperties()`。同步控制返回值与异步状态使用同一规则；驱动配置的范围应与电机固件一致。

`MotorProperties` 还带两个只读能力字段：

- `brake`：电机是否带机械抱闸，**只在按型号初始化时**由型号表 `motor_models.csv` 的 `brake` 列给出；其它初始化方式一律为 `false`。可用 `Motor::HasBrake()` 直接查询。
- `fw_version`：构造时查询到的固件版本（BCD `0xYYMMDDHH`），`0` 表示版本未知，也用于旧版固件。

`Motor::SetProperties()` 只更新上表的范围字段，不会覆盖 `kt`、`brake` 与 `fw_version`。旧名 `MotorPVTRanges` / `GetPVTRanges()` / `SetDriverPVTRanges()` 仍可用，但已标注弃用。

### 4.3 通过固件自动初始化创建

如果不需要预先了解电机参数，可仅提供电机索引。库会在首次创建时自动向电机固件查询 PVT 范围并完成初始化：

```cpp
auto motor = bus->GetMotor(1);
// 自动完成参数查询
motor->PosControl<0>(3.14f, 10.0f, 5.0f);
```

> **注意**：此方法在首次创建时会阻塞，等待电机返回参数响应。

### 4.4 获取已创建的电机实例

若只想获取此前已创建的电机（不触发新建），可使用 `SelectMotor`。如果该索引的电机尚未创建，返回 `nullptr`：

```cpp
auto motor = bus->SelectMotor(1);
if (motor) {
    auto status = motor->GetStatus();
}
```

也可通过 `GetMotors()` 获取当前总线上所有已创建电机的快照：

```cpp
auto motors = bus->GetMotors();
for (const auto& [idx, motor] : motors) {
    std::cout << "Existing motor ID: " << idx << std::endl;
}
```

### 4.5 扫描总线发现电机

当总线上电机索引未知时，可执行扫描操作。库会广播发现指令并收集响应：

```cpp
auto motors = bus->ScanMotors();
std::cout << "Discovered " << motors.size() << " motor(s)" << std::endl;
for (const auto& [idx, motor] : motors) {
    std::cout << "  Motor ID: " << idx << std::endl;
}
```

`ScanMotors()` 先使用普通 CAN 查询候选 ID，再对已响应的 ID 发送 CAN FD 查询。同一 ID 对两种协议均有响应时按 CAN FD 电机处理。

| EtherCAT 从站 | 起始 ID | 每批最多查询数 | 满批后等待时间 |
|---|---:|---:|---|
| 固定 2CAN、3CAN | 0 | 3 | 1 ms |
| 8CAN 网关 | 1 | 通道槽数与 3 中的较小值 | PDO 周期与 1 ms 中的较大值 |

混接时按目标从站选择扫描策略。8CAN 的零槽通道无法扫描。

扫描前，库会先清空当前 Bus 的缓冲区并等待短暂观察窗口，用于判断该 Bus 上是否已经存在持续上报的外部设备流量。如果检测到新流量，当前 Bus 会被标记为外部设备总线，`ScanMotors()` 直接返回空结果，不再继续全 ID 电机扫描。后续显式调用 `DetectExternalDevice()` 会重新观察 1 秒，并按最新结果更新该标记。

> 扫描操作会阻塞当前线程，等待电机响应完成。扫描结果会更新总线上的电机列表。

### 4.6 获取电池设备

当总线上挂载的是 BMS/电池设备而不是电机时，可通过 `GetBattery()` 获取电池包装器：

```cpp
auto battery = bus->GetBattery(0);
```

调用 `GetBattery()` 后，当前 Bus 会被视为外部设备总线，后续 `ScanMotors()` 会直接返回空结果；已知 ID 的电机包装器创建、选择和获取不受该标记限制。

电池对象提供两类能力：

- 状态监听：`GetStatus()` 返回 `0x3F4`、`0x2F4`、`0x0F4`、`0x1F4` 汇总后的状态快照。
- 主控命令：可通过 `SendPassiveCommands()` 或薄封装方法如 `ClearFault()`、`RequestCharging(bool)`、`AllowDischarge(bool)` 向 `0x4F4 + 2 * idx` 发送控制位。

如果需要订阅状态变化，可注册回调：

```cpp
battery->SetOnStatus([](const encos::BatteryStatus& status) {
    if (status.state.has_value()) {
        std::cout << "SOC: " << status.state->soc * 100.0f << "%" << std::endl;
    }
});
```

每条有效电池状态报文都会更新对应状态分组，并在接收线程中同步触发一次回调。回调携带当前汇总快照；未被本帧更新的分组可能来自较早的报文，不保证多个分组来自同一采样时刻。

### 4.7 管理灵巧手网关

通过连接到网关的 `Bus` 获取管理对象。选择与灵巧手网关实际相连的物理接口或转发总线。
默认设备基址为 `0x001`，有效范围为 `1–247`。总线上只有一台灵巧手网关时，可用
`GetDexHand(0)` 通过广播地址查询当前基址。EtherCAT 三总线十槽 PDO 要求使用非零 CAN ID。

```cpp
auto* hand = bus->GetDexHand(0x001);
const auto points = hand->GetSamplePoints();
const auto saved = hand->SetSamplePoints({750, 875});

const auto address = hand->SetBaseId(0x015);
if (address.value) {
    hand = bus->GetDexHand(*address.value);
    auto* motor = bus->GetMotor(*address.value, 1U, encos::MotorModel::EC_DEXTEROUS_HAND);
    // 用新基址对应的子电机对象继续控制。
}
```

管理方法立即发送短帧并等待应答，默认使用经典 CAN，等待时间为 500 ms。可通过
`DexHandRequestOptions` 启用 CAN FD + BRS 或调整等待时间。同一请求地址一次允许一个管理请求。
用 `reply.status` 区分固件拒绝、保存失败、固件忙和本地超时或取消，成功时 `reply.value`
包含固件返回的参数。

用 `EC_DEXTEROUS_HAND` 型号创建带子 ID 的关节时，初始化直接加载该型号的预置参数。

采样点的单位为 0.1%，`750` 和 `875` 分别表示 75.0% 和 87.5%。查询读取已保存的值，
设置应答使用当前时序，新采样点在网关重启后生效。基址设置应答沿用请求 ID，之后网关立即使用新基址。
管理对象随总线销毁，可用 `encos::DeleteDexHand()` 提前释放。
在单线程 Emscripten C++ 中，应等管理调用返回后再销毁设备或其父对象。

### 4.8 配置设备状态缓存超时

在取得设备实例后调用 `SetStatusTimeout(std::chrono::milliseconds)`。同一实例的所有使用者共享设置，其他设备的超时值独立。以下示例假设应用已根据 IMU 上报周期和链路抖动选择了 20 ms 的有效期。

```cpp
auto* imu = bus->GetImu(0);
if (imu) {
    imu->SetStatusTimeout(std::chrono::milliseconds{20});
    const auto timeout = imu->GetStatusTimeout();
    const auto status = imu->GetStatus();
    if (!status.quaternion || !status.angular_velocity) {
        // 当前姿态不可用，通知控制器执行故障处理。
    }
}
```

| 设备 | 默认超时 | 状态失效规则 |
| --- | ---: | --- |
| `Imu` | 1000 ms | 加速度、角速度、欧拉角、四元数按各自的接收时间独立过期，失效字段为空 |
| `Battery` | 1000 ms | 状态、温度、主动命令独立过期，错误帧缺失或超时后 `error.comm_timeout` 为真 |
| `Pms` | 2000 ms | 三组报文缺任一组或任一组超时，`GetStatus()` 返回 `std::nullopt` |
| `Glove` | 0 ms | 50 个编码器独立计时，过期角度为空，校准等待时间不变 |
| `Motor` | 0 ms | 时间限制和 `SetMaxStatusLifeCycle()` 各自生效，`GetStatus(0)` 仍检查时间，过期后清除滤波历史 |

- 0 ms 关闭时间限制。负值抛出 `std::invalid_argument`，保留原设置。调整阈值不会刷新接收时间，延长或关闭超时也不会恢复已过期的数据。
- 依据单调时钟和最近一次成功解码的时间判断。超过阈值即失效，收到相同数值的合法新帧也会刷新对应分组。设置只影响本地状态缓存，电机固件的 CAN 看门狗由 `SetCanTimeout()` 单独配置。
- `GetStatus()` 和接收回调使用相同的过期规则。完全断流时没有新回调，应用应在控制循环中定期读取并检查状态，主动处理缺失的必需字段。
- Node.js 提供 `setStatusTimeout(timeoutMs)` 和 `getStatusTimeout()`，WASM 可在电机、电池、IMU 上使用。参数为 0 至 2147483647 的整数毫秒值。

---

## 五、Motor 常用操作

`Motor` 提供标零、参数配置、状态读取和运动控制等方法。以下按功能分组简要说明，并标注各方法的阻塞行为。

### 5.1 标零

| 方法 | 说明 | 阻塞行为 |
|------|------|----------|
| `ResetZeroPos(bool wait_for_ack = true)` | 将当前位置设为零点 | `wait_for_ack=true` 时阻塞等待确认，`false` 时不等待写入确认 |
| `SetPos(double now_pos)` | 将当前位置读数写为指定坐标值（rad） | **阻塞**等待确认，超时返回 `false` |

带子 ID 的电机通过 [F0 40 标零指令](submotor.md#子电机标零) 保存输出轴角度到 Flash，要求物理 ID 为 11 位且固件支持该指令。普通电机沿用广播协议。

限位校准（原先的 `GotoLimit`/`GotoZero`/`Calibrate`）已随新版协议下线，需要找限位或一键回零时请在上层自行实现。

### 5.2 设置参数

`Motor` 提供一系列 `SetXxx` 方法用于修改电机固件参数，均带有 `wait_for_ack` 参数（默认 `true`）：

- `wait_for_ack = true`：**阻塞**等待电机确认后返回
- `wait_for_ack = false`：发送指令后立即返回，不等待确认

```cpp
motor->SetCurPI(1.0f, 0.1f);                         // 阻塞，设置电流环 PI
motor->SetSpdPI(0.5f, 0.05f);                        // 阻塞，设置速度环 PI
motor->SetPosPD(10.0f, 1.0f);                        // 阻塞，设置位置环 PD
motor->SetPVTPosRange({-12.5f, 12.5f});              // 阻塞，设置 PVT 位置范围
motor->SetPVTSpdRange({-40.0f, 40.0f});              // 阻塞，设置 PVT 速度范围
motor->SetPVTCurRange({-20.0f, 20.0f});              // 阻塞，设置 PVT 电流范围
motor->SetCanTimeout(100);                           // 阻塞，设置 CAN 超时 ms
```

### 5.3 读取参数

使用模板方法 `GetParameter<Param>()` 查询电机固件参数，返回类型由模板参数自动推导：

```cpp
float pos = motor->GetParameter<encos::MotorParameter::Position>();     // rad
float spd = motor->GetParameter<encos::MotorParameter::Speed>();        // rad/s
float cur = motor->GetParameter<encos::MotorParameter::Current>();      // A
auto gains = motor->GetParameter<encos::MotorParameter::SpdKpKi>();     // KpKi<float>
```

新版协议新增的查询：

```cpp
uint32_t product_id = motor->GetParameter<encos::MotorParameter::ProductId>();        // 0x30
uint32_t hw_version = motor->GetParameter<encos::MotorParameter::HardwareVersion>();  // 0x31，BCD 0xYYMMDDHH
uint32_t fw_version = motor->GetParameter<encos::MotorParameter::FirmwareVersion>();  // 0x32，BCD 0xYYMMDDHH
auto angle = motor->GetParameter<encos::MotorParameter::EncoderAngle>();              // 0x27
```

> **阻塞行为**：`GetParameter` 会发送查询指令并**阻塞等待**电机响应，返回后才继续执行；超时抛出 `std::runtime_error`。完整支持的参数列表见 API 头文件。

`encos::SetMotorRetryCount(unsigned int retry_count)` 设置进程内所有电机 `GetParameter` 的超时重试次数，
`encos::GetMotorRetryCount()` 返回当前值。默认额外重试 1 次；设为 0 后只发送一次，超时即抛出异常。
设置和读取均为线程安全；每次调用开始时读取配置，修改不影响已开始的调用。每次尝试最多等待 200ms，
该设置不重复控制、写参数、扫描或日志操作。例如，测量单次查询延迟前调用 `encos::SetMotorRetryCount(0)`，
可避免成功重试掩盖首次超时。


> **固件版本**：驱动通常在构造电机时发送固件版本查询（0x32）并记入 `GetProperties().fw_version`。`EC_DEXTEROUS_HAND` 子电机直接加载型号预置，初始 `fw_version` 为 0。`ProductId`/`HardwareVersion`/`FirmwareVersion`/`EncoderAngle` 属于新版查询，旧版固件不支持时会超时抛异常。`BrakeStatus` 属于旧版协议；新版协议不再提供该查询，无应答时同样会超时。`fw_version == 0` 也可能表示版本探测未收到应答，应结合设备固件能力判断。

### 5.4 运动控制

所有控制方法均采用模板参数 `FeedbackType` 决定反馈行为：

- `FeedbackType == 0`：指令发送后立即返回 `void`（**非阻塞发令**）
- `PVTControl` 的 `FeedbackType == 1`，其他运动控制的 `FeedbackType == 1/2/3`：**阻塞等待**电机反馈，返回对应的反馈结构体；超时返回带 `NoResponse` 的默认结构体。

> 当使用非阻塞发令（`FeedbackType == 0`）时，方法不会返回电机状态。如需获取状态，参见 [第七章](#七电机控制流)。

#### PVT 力位混控（详细介绍）

```cpp
template <int FeedbackType>
auto PVTControl(float kp, float kd, float pos, float spd, float torque);
```

参数分别为比例增益、微分增益、目标位置（rad）、目标速度（rad/s）、目标扭矩（Nm）。

示例：

```cpp
// 非阻塞发令
motor->PVTControl<0>(10.0f, 1.0f, 0.5f, 1.0f, 5.0f);

// 阻塞等待反馈
auto fb = motor->PVTControl<1>(10.0f, 1.0f, 0.5f, 1.0f, 5.0f);
// fb 包含位置、速度、电流、温度等字段
```

#### 其他控制方法

以下方法与 `PVTControl` 具有类似的模板签名和反馈行为，仅控制模式不同：

| 方法 | 说明 |
|------|------|
| `PosControl<FeedbackType>(position, speed, current, feedback)` | 位置控制 |
| `SpdControl<FeedbackType>(speed, current, feedback)` | 速度控制 |
| `CurControl<FeedbackType>(current, feedback)` | 电流控制 |
| `TorControl<FeedbackType>(torque, feedback)` | 扭矩控制 |
| `Stop<FeedbackType>(mode, current, feedback)` | 刹车/停止，支持多种制动模式 |
| `Brake(bool enabled, bool wait_for_ack)` | 机械抱闸控制（按固件版本选择指令） |

`PosControl`、`SpdControl`、`CurControl`、`TorControl` 和 `Stop` 带有 `feedback` 参数（默认等于模板参数 `FeedbackType`）。模板参数为 `0` 时，可以在运行期选择是否请求反馈及反馈类型，但函数仍返回 `void`；模板参数为 `1/2/3` 时，`feedback` 必须与之相同，否则抛出 `std::invalid_argument`。`Brake` 使用独立的 `wait_for_ack` 参数。`PVTControl` 无此参数，无论模板参数为 `0` 还是 `1`，都会请求类型 1 反馈。

`Stop()` 的制动模式随固件版本不同：旧版固件按 `MotorStopMode` 原样发送 CTRL_MODE 2/3/4（2 为变阻尼控制模式并忽略电流，3 为能耗制动、4 为再生制动，后两者把 `current` 当作刹车电流阈值）；新版固件把三种模式统一映射为 CTRL_MODE 2（阻尼制动），`current` 作为制动电流上限。例如，模板参数为 `0` 时，可指定 `feedback` 请求异步状态，再通过回调或 `GetStatus()` 获取：

```cpp
// 非阻塞请求类型 1 反馈，调用本身返回 void
motor->PosControl<0>(3.14f, 10.0f, 5.0f, 1);

// 如需在调用中等待并取得反馈，使用模板参数 1
auto fb = motor->PosControl<1>(3.14f, 10.0f, 5.0f);
```

`Brake(bool enabled, bool wait_for_ack = true)` 控制机械抱闸。驱动根据 `GetProperties().fw_version` 选择指令，使用电机自身 CAN ID 发送 3 字节数据。

| 调用 | 旧版（版本为 0） | 新版（版本非 0） | 两版均接受的 2 字节确认包 |
|---|---|---|---|
| `Brake(true)` 抱紧 | `75 00 00` | `74 00 00` | `A0 00` 或 `C0 00` |
| `Brake(false)` 释放 | `75 00 01` | `74 00 01` | `A0 01` 或 `C0 01` |

默认等待状态匹配的确认包，超时返回 `false`。`wait_for_ack = false` 时发送内容不变，返回 `true` 仅表示发送流程完成。固件版本探测无应答时，驱动按旧版发包。

`HasBrake()` 表示型号是否配备抱闸。只有旧版协议支持单独查询 `GetParameter<MotorParameter::BrakeStatus>()`，其返回类型为 `uint16_t`，`0` 表示抱紧，`1` 表示释放。

> **生命周期**：`Motor*` 是管理器拥有的非拥有指针。`DeleteBus()` 会级联删除其设备，`DeleteAdapter()` 会级联删除其 Bus 和设备；删除完成后，相关 `Motor*` 全部失效。必须在父对象删除前结束对这些指针的使用。

---

## 六、电机获取到使用示例

### 示例 1：扫描并控制电机（EtherCAT）

```cpp
#include <iostream>
#include <thread>
#include <encos/encos_driver.h>

int main() {
    // 创建 EtherCAT 适配器
    auto adapter = encos::MakeAdapter("Ethercat", "eth0");
    std::this_thread::sleep_for(std::chrono::seconds(1));

    // 获取从站 0 的总线 0
    auto bus = adapter->GetBus(0, 0);

    // 扫描总线上的电机
    auto motors = bus->ScanMotors();
    std::cout << "Discovered motors: ";
    for (const auto& [idx, motor] : motors) {
        std::cout << idx << " ";
    }
    std::cout << std::endl;

    // 周期性地对所有发现的电机发送速度指令
    while (true) {
        for (const auto& [idx, motor] : motors) {
            motor->SpdControl<0>(1.0f, 2.0f);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    return 0;
}
```

### 示例 2：直接创建已知型号电机（CAN FD）

```cpp
auto adapter = encos::MakeAdapter("Can", "can0");
auto bus = adapter->GetBus(0);

// 第三个参数为 true，明确按 CAN FD 电机创建
auto motor = bus->GetMotor(1, encos::MotorModel::EC_A4310_P2, true);

// 发送 PVT 力位混控指令
motor->PVTControl<1>(10.0f, 1.0f, 0.5f, 1.0f, 5.0f);
```

`GetMotor(index, model, true)` 中的 `true` 表示后续报文使用 CAN FD；如果电机使用普通
CAN，应传入 `false`。不确定协议或需要自动发现时，使用 `ScanMotors()`：扫描会先查询
CAN FD，再查询普通 CAN；同一 ID 同时响应时，返回的电机会按 CAN FD 处理。

---

## 七、电机控制流

`EncosDriver` 提供了三种电机控制流，分别适用于不同的实时性要求和应用场景。所有控制流均围绕控制指令的反馈机制展开。

### 7.1 发送-应答模式

**适用场景**：需要即时获取电机当前状态的场合，如单步调试、位置确认。

在调用控制指令时，将 `PVTControl` 的模板参数 `FeedbackType` 设为 `1`，或将其他运动控制接口设为 `1/2/3`，函数会**阻塞等待**电机返回匹配类型的反馈或超时。收到反馈时返回解析结果，超时时返回 `error == MotorError::NoResponse` 的默认结构体：

```cpp
// PVT 控制，阻塞等待反馈
auto fb = motor->PVTControl<1>(10.0f, 1.0f, 0.5f, 1.0f, 5.0f);
// fb 包含位置(rad)、速度(rad/s)、电流(A)、温度(°C)等字段

// 位置控制，阻塞等待反馈
auto fb2 = motor->PosControl<1>(3.14f, 10.0f, 5.0f);
```

**特点**：
- 调用线程阻塞，直到收到电机响应或超时
- 一次调用完成"发令+收状态"，逻辑简单直观
- 返回值类型由模板参数精确决定，不会出现缺失值
- 不依赖外部状态缓存，数据实时性最好
- 高频调用时阻塞开销较大

### 7.2 发送-回调模式

**适用场景**：高频周期性控制，需要异步接收电机状态但不希望阻塞发令线程。

将模板参数 `FeedbackType` 设为 `0`（非阻塞），同时在函数参数中传入所需的回报类型（`feedback ≥ 1`）。指令发送后函数立即返回 `void`，电机异步返回的状态将通过 `Motor::SetOnStatus` 注册的回调函数递送给用户：

```cpp
// 1. 注册状态回调
motor->SetOnStatus([](const encos::MotorStatus& status) {
    std::cout << "Pos: " << status.position
              << " Spd: " << status.speed << std::endl;
});

// 2. 非阻塞发令，但通过 feedback 参数请求电机返回状态
motor->SpdControl<0>(1.0f, 2.0f, 1);  // 第三个参数 feedback=1 请求反馈
```

**特点**：
- 发令非阻塞，适合高频控制循环（如 1kHz 发令）
- 电机状态通过回调异步通知，无需主动查询
- 回调在适配器接收线程中执行，应注意线程安全
- 回调触发时机取决于总线负载和电机响应速度

### 7.3 发送-轮询模式

**适用场景**：最常见的高频控制逻辑，控制循环与状态查询分离，如主循环发令、监控线程查询状态。

将模板参数 `FeedbackType` 设为 `0`，并通过 `feedback = 1` 请求异步反馈。调用不等待应答；收到反馈后缓存会更新，用户可通过 `Motor::GetStatus()` 读取。`feedback = 0` 不请求反馈，只有另有主动上报来源时才能持续更新缓存。`PVTControl<0>` 总会请求类型 1 反馈。

```cpp
// 高频控制循环（不等待应答）
while (running) {
    motor->SpdControl<0>(1.0f, 2.0f, 1);  // 请求异步反馈以更新缓存
    auto status = motor->GetStatus();    // 可能是上一周期反馈；尚未收到时为空
    if (status) {
        // 在此使用状态；避免在高频循环中逐帧输出日志。
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
}
```

**潜在问题**：由于状态是缓存的，`GetStatus()` 返回的可能是**许久之前**的状态。如果电机已离线或通信中断，用户仍可能读到旧数据而误以为电机正常工作。

为解决轮询模式下旧状态污染的问题，库引入了**状态生命周期（Life Cycle）**机制。其核心思想是：将每个缓存状态视为有"保质期"的数据，每次读取都会消耗其生命周期，过期即自动清除。

#### 生命周期工作原理

1. **状态写入（新数据到达）**：当适配器收到电机的状态数据包时，将该状态存入缓存，并将其生命周期重置为最大值 `max_life_cycle`。

2. **状态读取（GetStatus）**：每次调用 `GetStatus()` 时，会从缓存中读取状态，并将该状态的生命周期扣减 `life_cycle_deduction`（默认值为 `1`）。

3. **过期清理**：如果生命周期被扣减至 `0` 及以下，该状态条目会被**立即删除**。此时再次调用 `GetStatus()` 将返回 `std::nullopt`，提示调用者当前没有有效状态。

```cpp
// 获取状态（默认扣减 1 点生命周期）
auto status = motor->GetStatus();           // deduction = 1

// 仅读取状态而不扣减生命周期（ peek 模式）
auto peek_status = motor->GetStatus(0);     // deduction = 0，不消耗生命周期

// 一次性大量扣减生命周期
auto consumed_status = motor->GetStatus(10); // deduction = 10
```

#### 生命周期配置

可在**适配器级别**配置生命周期，影响该适配器下所有电机；也可使用 `motor->SetMaxStatusLifeCycle()` 单独调整某个电机：

```cpp
// 设置状态最大生命周期为 5
// 意味着一个状态最多可被读取 5 次（默认 deduction=1）后过期
adapter->SetMaxStatusLifeCycle(5);

// 禁用生命周期机制（默认值 INT_MAX，状态永不过期）
adapter->SetMaxStatusLifeCycle(std::numeric_limits<int>::max());

// 查询当前配置
int cycle = adapter->GetMaxStatusLifeCycle();
```

#### 用户代码-Motor 类-电机跨职能流程图

下图从三个参与方的角度展示了轮询模式下的通信路径，以及状态缓存从写入、读取、扣减到过期清理的完整生命周期：

![用户代码-Motor-电机通信与生命周期流程图](diagrams/motor_polling_lifecycle_flow.svg)

#### 生命周期建议配置

对于发送-轮询模式，建议优先将：

```cpp
adapter->SetMaxStatusLifeCycle(2);  // 或 3
```

配置为 `2~3`。这个数值可理解为：**每一轮电机控制流程对应允许读取状态 2~3 次**。这里的“一轮控制流程”通常指一次控制指令发出后，到下一次来自同一电机的新状态帧覆盖旧缓存之前的这段时间。

- 配置为 `2`：适合“控制线程发令 + 一个监控线程读取”的常见模型。第一次读取通常由主控制逻辑消费，第二次读取留给日志、保护逻辑或上位机监控；若之后仍无新状态到达，缓存会尽快失效，能更早暴露链路中断或电机离线问题。
- 配置为 `3`：适合除了主控制逻辑外，还存在额外一个状态消费者的场景，例如监控线程与录波线程都需要各读取一次。它比 `2` 略宽松，但仍能把旧状态限制在很短的可见窗口内。

不建议将生命周期配置得过大。数值越大，旧状态在缓存中的存活时间越长，`GetStatus()` 就越可能在通信已中断时仍返回“看起来正常”的历史数据，导致离线检测、故障判定或状态同步滞后。除非你明确需要让多个独立模块重复消费同一帧状态，否则应优先使用 `2`，在确有额外读取需求时再提高到 `3`。



### 7.4 电机状态数据结构

在发送-回调和发送-轮询模式中，电机状态均通过 `encos::MotorStatus`（即 `MotorFeedbackMsg1`）传递，其结构如下：

```cpp
struct MotorStatus {
    MotorError error = MotorError::NoResponse;
    float position = NaN;            // rad
    float speed = NaN;               // rad/s
    float current = NaN;             // A
    float motor_temperature = NaN;   // °C
    float mos_temperature = NaN;     // °C
};
```

> **注意**：`MotorStatus` 虽然包含了所有可能的回报数据，但**实际填充的字段取决于你设置的回报类型**。例如，当回调中设置 `feedback = 2` 时，电机可能只返回位置、电流和温度，此时 `speed` 字段将保持默认值 `NaN`。在读取状态数据前，建议检查字段是否为 `NaN`，或使用 `std::isnan()` 进行判断。

这与发送-应答模式不同：后者由模板参数决定返回值类型（`MotorFeedbackMsg1` / `MotorFeedbackMsg2` / `MotorFeedbackMsg3`）。仍应检查 `error`：超时返回 `NoResponse`，不能把默认字段视为有效测量值。

### 7.5 控制流对比

| 特性 | 发送-应答模式 | 发送-回调模式 | 发送-轮询模式 |
|------|--------------|--------------|--------------|
| 阻塞性 | 阻塞 | 非阻塞 | 非阻塞 |
| 状态获取方式 | 返回值直接携带 | `SetOnStatus` 回调 | `GetStatus()` 主动查询 |
| 实时性 | 最高（当前指令对应状态） | 高（异步通知） | 中（依赖缓存，需配合生命周期） |
| 适用频率 | 低频（<100Hz） | 高频 | 高频 |
| 线程模型 | 单线程同步 | 多线程（发令+回调） | 多线程（发令+查询） |
| 额外配置 | 无 | 需注册回调 | 建议配置生命周期 |

### 7.6 控制流程图

下图展示了三种控制流的交互方式。生命周期细节仅属于发送-轮询模式的缓存管理策略，因此不再放入总览图中：

![电机控制流程图](diagrams/motor_control_modes_overview.svg)

---

## 八、bench / stress 测试工具

`bench` 和 `stress` 命令已合并到 `motor_cli` 的 `emcli bench` 和 `emcli stress`。请参阅 `motor_cli` 仓库的文档获取使用说明。

```bash
./build/emcli bench Can:can0
./build/emcli stress Ethercat:eth0
```

## 九、Linux 系统配置与线程部署建议

新版本驱动不要求 CPU 隔离，也不会把通信线程绑定到固定 CPU。Linux 部署主要需要确认
总线访问权限和实时线程优先级权限。这些是正常运行的基础条件，不代表普通桌面内核能
保证每个控制周期准时完成；毫秒级周期的长尾排查与调优见 9.7 节。

### 9.1 基础运行权限

#### EtherCAT 相关权限

`Ethercat` 插件需要底层网络访问权限。安装阶段程序会尝试为相关可执行文件设置：

- `CAP_NET_RAW`
- `CAP_NET_ADMIN`

如果这些权限可用，程序会自动完成底层资源获取，用户通常不需要手工打开网口或单独申请文件描述符。

程序还会通过受限的线程优先级 helper，把插件通信 loop 设置为 `SCHED_FIFO 50`。helper
只持有 `CAP_SYS_NICE`，且只能修改直接调用进程中的目标线程。若安装阶段未成功设置
capability，创建适配器时会尝试通过 GUI 显式授权。Linux 的 `Ethercat` 和 `Can`
要求该步骤成功：拒绝授权或设置失败会使构造抛出异常；通信 loop 中再次设置失败也会
退出 loop。其他插件可能仅警告并继续，不能据此假定所有适配器都会降级运行。

#### CAN 相关权限

`Can` 插件会在具备权限时检查 CAN 口配置，并在需要时完成初始化。默认仲裁段位率为
1000000 bit/s，可通过 `extend.bitrate` 覆盖；以下命令仅展示默认仲裁段配置：

1. `ip link set <ifname> down`
2. `ip link set <ifname> type can bitrate 1000000`
3. `ip link set <ifname> up`

也就是说，**CAN 端口启用与 bitrate 配置由程序自动处理**，用户通常不需要手工先执行这些命令；相应权限在安装时程序会自动尝试赋予，如果赋予失败则需要根据错误提示手动处理。

### 9.2 本程序的线程模型

可以把程序理解为下面几类线程：

1. **你的控制线程**
   - 由你自己创建
   - 负责主控制循环、轨迹规划、状态机、监控等逻辑
   - 调用 `Motor::PosControl/SpdControl/PVTControl/GetStatus/...`

2. **驱动通信线程**
   - 创建 `Adapter` 后，驱动会自动启动内部通信线程
   - 它负责和总线、电机进行收发

如果使用 `SetOnStatus()`，回调是在适配器接收线程上下文中同步执行的，不是独立的第三类
线程；因此回调逻辑应尽量轻量，不要在回调里做阻塞操作。

### 9.3 驱动内部已自动处理的部分

- `Can` 会自动启用接口并完成基础配置。
- CAN、EtherCAT、USB-Serial、SLCAN、Ethernet 和 RelayWs 的主通信 loop 会自动请求
  `SCHED_FIFO 50`。
- 驱动不会修改任何线程的 CPU affinity，也不要求更改内核启动参数。

### 9.4 用户线程优先级设置

应用自己的控制线程可以复用驱动提供的接口：

```cpp
#include <utils/thread_priority.h>

std::thread control_thread([]() {
    if (!encos::utils::SetCurrentThreadPriority(48)) {
        // 授权被拒绝或当前平台不支持，线程仍可继续运行。
    }
    while (true) {
        // 控制循环
    }
});
```

建议优先级分配如下：

- 驱动通信线程：`50`
- 用户主控制线程：`45 ~ 49`
- 辅助监控线程：`40 ~ 44`

不要把你的控制线程优先级设置得高于驱动通信线程。否则在高负载时，控制线程可能反过来压制底层收发线程，导致状态回传变慢，甚至放大超时和抖动。

### 9.5 优先级继承注意事项

这一点需要特别注意：**只把线程改成实时优先级还不够，锁的优先级继承同样重要。**

原因是高优先级控制线程经常会和其他线程共享：

- 状态缓存
- 控制命令队列
- 日志队列
- 用户自定义状态机数据

如果一个低优先级线程先持有锁，而高优先级线程随后等待这把锁，就会出现**优先级反转**。这会直接破坏实时性，表现为控制周期偶发拉长、状态读取抖动，甚至看起来像随机卡顿。

程序内部已经对部分关键锁启用了 `PTHREAD_PRIO_INHERIT`，但**你自己在应用层创建的 mutex 不会自动获得这个属性**，需要手动设置。

参考写法：

```cpp
#include <pthread.h>

pthread_mutex_t g_mutex;

void InitRealtimeMutex() {
    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_setprotocol(&attr, PTHREAD_PRIO_INHERIT);
    pthread_mutex_init(&g_mutex, &attr);
    pthread_mutexattr_destroy(&attr);
}
```

建议：

- 实时线程之间共享的数据尽量少
- 锁保护区尽量短
- 不要在持锁期间做日志、内存分配、文件 IO 或阻塞等待
- 若必须跨线程传递数据，优先采用无锁队列、双缓冲或单生产者/单消费者结构

### 9.6 排查建议

如果仍然出现周期抖动或高丢包率，建议依次确认：

1. helper 的 `CAP_SYS_NICE` 和通信线程实时优先级是否生效
2. 需要明确批次边界时，在初始化完成后先启用软同步模式，再于每轮发令后显式调用
   `bus->Commit()`。同时检查负载；EtherCAT 待发帧超过 4 帧时会裁剪旧帧，软同步不保证不丢帧
3. 应用控制线程是否使用低于驱动通信线程的合理优先级
4. 是否存在普通线程长时间持锁导致的优先级反转
5. 日志、内存分配、文件 IO 或其他阻塞工作是否进入实时路径
6. 报文是否已进入内核，但通信线程迟迟未获得 CPU；此时应检查内核工作队列、中断和
   抢占模式，而不能仅凭接收函数耗时或反馈缺口判断网口丢包

支持运行诊断的 Ethernet 网关会在 warn 日志中报告 `network diagnostic`，包含 slave/IP、
端口或队列及累计错误计数。`rx_fifo_overflow` 表示板内 FIFO 溢出，`timeouts`（DMA）
表示发送 DMA 超时，`queue_or_session_rejected` 表示 UDP 入队或会话拒绝。
`baseline(since boot)` 是历史累计值，`(+N)` 才是相对上次快照的增量；相同快照不重复输出。
需同时更新 driver 和网关固件；完全断链时以心跳超时日志为准。

Node/V8 等托管运行时建议在创建适配器前设置 `ENCOS_MEMORY_LOCK=none`，避免进程级
`mlockall` 与 GC 的 `madvise(MADV_DONTNEED)` 冲突；新版 emcli 默认采用此设置。
它保留通信线程实时优先级，但不锁定进程内存，因此仍需关注缺页带来的延迟。
原生 C++ 默认保持 `all`；环境变量不会解除此前已锁定的内存。

### 9.7 性能调优注意事项

**实时优先级和完整 WKC 不保证每个控制周期准时完成。** 实测中，报文已进入内核，
FIFO 50 通信线程仍可能延迟数毫秒才处理。DRM 显示轮询 `output_poll_execute` 曾阻挡
已唤醒线程；也观察到线程睡眠期间的长延迟，不能把所有反馈缺口都视为网口丢包。

建议：

- 用 Tracy 区分发送、接收与其他阶段，结合内核收包时间戳、调度和工作队列事件定位。
- 动态抢占内核可用 `sudo cat /sys/kernel/debug/sched/preempt` 确认模式。
  `preempt=full` 能减轻部分长尾，但不等同于 PREEMPT_RT，也不保证严格的周期上限。
- 分别对照图形应用、DRM 轮询和 CPU 空闲状态；仅绑定通信线程 CPU 未必有效。
  `/dev/cpu_dma_latency` 的临时约束可用于排查，但强约束会增加功耗，结束后应释放。
- 保留丢弃旧控制批次的策略，分别统计超周期、WKC、队列裁剪和电机反馈缺口，
  避免增大队列掩盖调度停顿。
- 用实际负载持续压测，关注 P99.9、最大延迟和超周期次数，短测零缺口不代表修复。

三网关、64 模拟电机、1 ms 周期下，仅 `full` 的 10 分钟复测仍有毫秒级长尾；
增加 0 µs 空闲延迟约束后，同长度测试收发均为 38,400,000，零裁剪，交换周期最大
1.266 ms。但放宽到 10 µs 后，120 秒内再次出现 DRM 阻挡和 192 条反馈缺口。
0 µs 长测的 DRM 工作在 CPU 12，通信线程未进入该 CPU，存在执行位置的混杂因素；
不能把零缺口全部归因于空闲约束，也不能据此承诺严格 1 ms 或认定 DRM 干扰已消除。

#### 启用 `preempt=full`

支持 `CONFIG_PREEMPT_DYNAMIC=y` 且提供下列 debugfs 接口的内核，可不重启切换。
先记录原模式，写入后输出中的 `(full)` 表示当前生效：

```bash
sudo cat /sys/kernel/debug/sched/preempt
preempt_before=$(sudo cat /sys/kernel/debug/sched/preempt | sed -n 's/.*(\([^)]*\)).*/\1/p')
printf 'full\n' | sudo tee /sys/kernel/debug/sched/preempt
sudo cat /sys/kernel/debug/sched/preempt
```

若 debugfs 未挂载，先执行 `sudo mount -t debugfs debugfs /sys/kernel/debug`；挂载后
仍无该接口，需检查内核配置，不能仅靠创建文件启用。恢复时，在同一终端执行：

```bash
printf '%s\n' "$preempt_before" | sudo tee /sys/kernel/debug/sched/preempt
```

需要开机生效时，Ubuntu/Debian 的 GRUB 用户可用 `sudoedit /etc/default/grub`，在
现有 `GRUB_CMDLINE_LINUX_DEFAULT` 引号内追加 `preempt=full`（已有 `preempt=` 时替换，
保留其他参数），执行 `sudo update-grub` 后在计划重启时生效。重启后检查
`cat /proc/cmdline` 和上述 debugfs 输出；撤销则移除新增参数或恢复原值，再更新 GRUB、
重启。`full` 不等同于 PREEMPT_RT，参数含义见[内核启动参数文档](https://docs.kernel.org/admin-guide/kernel-parameters.html)。

#### 设置 CPU 空闲延迟约束

这是全局 CPU 退出空闲状态的延迟约束，单位为 µs，不改变控制周期，也不是实际延迟
保证。下面以 `10` µs 为例；改为 `0` 更严格，本机实测会使 CPU 使用 POLL，增加功耗。
在独立终端前台运行，保持进程存活，再从另一终端启动控制或压测：

```bash
sudo python3 - 10 <<'PY'
import signal
import struct
import sys

latency_us = int(sys.argv[1])
if latency_us < 0:
    raise SystemExit("延迟约束必须非负")
with open("/dev/cpu_dma_latency", "wb", buffering=0) as request:
    request.write(struct.pack("=i", latency_us))
    print(f"已请求 CPU 空闲延迟 <= {latency_us} us；Ctrl+C 释放", flush=True)
    try:
        while True:
            signal.pause()
    except KeyboardInterrupt:
        pass
PY
```

写入成功后才会打印提示；可用 `sudo fuser /dev/cpu_dma_latency` 确认持有进程。
按 Ctrl+C 退出即释放本次请求；其他进程的请求仍有效。**不能用一次性的 `echo` 代替**：
接口要求特定数值格式，并且关闭文件描述符就撤销请求。无需重启，详见
[PM QoS 接口文档](https://docs.kernel.org/power/pm_qos_interface.html)。

#### 临时关闭 DRM 显示轮询

先记录原值，再关闭并读回，预期为 `N`。这是显示接口连接检测，不是屏幕刷新；
关闭后可能影响显示器、KVM 或扩展坞的热插拔识别，适合固定接屏环境的对照测试。

```bash
drm_poll_before=$(sudo cat /sys/module/drm_kms_helper/parameters/poll)
printf 'N\n' | sudo tee /sys/module/drm_kms_helper/parameters/poll
sudo cat /sys/module/drm_kms_helper/parameters/poll
```

测试后在同一终端恢复原值：

```bash
printf '%s\n' "$drm_poll_before" | sudo tee /sys/module/drm_kms_helper/parameters/poll
sudo cat /sys/module/drm_kms_helper/parameters/poll
```

从 `N` 恢复为 `Y` 后，参数读回不代表轮询工作已经重新启动。本机 X11 会话在普通用户
图形终端执行 `xrandr --query` 触发探测后，已通过工作队列轨迹确认轮询恢复；Wayland
不能依赖 Xwayland 的 `xrandr`，需使用桌面环境的显示设置重新探测并验证。Linux 6.17
该路径还会调用驱动的 HPD 禁用回调，不能保证硬件热插拔中断不受影响，见
[DRM 探测实现](https://github.com/torvalds/linux/blob/v6.17/drivers/gpu/drm/drm_probe_helper.c)。
