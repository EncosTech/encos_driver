# EncosDriver 架构设计

## 一、设计目标

EncosDriver 面向上层控制程序提供统一的电机与外设接口，并把设备控制语义与具体通信链路隔离。应用只需要选择 Adapter、Bus 和设备，不需要针对 EtherCAT 或 USB 串口分别实现控制算法。

系统以 CAN 数据报作为统一的业务消息：一条消息包含 CAN ID、帧属性、有效数据长度和最多 8 字节数据。CAN 本身是标准总线协议；EtherCAT 与 UsbSerial 插件不定义新的电机控制语义，只负责将同一条 CAN 数据报封装到各自的传输载体中，并在接收端还原。

整体设计遵循以下原则：

- **控制与传输解耦**：`Motor` 负责控制量编解码，Adapter 插件负责数据报传输。
- **分层管理**：Adapter 管理物理接口，Bus 表示逻辑 CAN 总线，Motor 表示单个设备。
- **统一路由**：接收数据按 Adapter、Bus 和 CAN ID 路由到对应设备。
- **兼顾实时与易用性**：默认直接发送；需要周期对齐时可启用软同步批量提交。
- **集中管理生命周期**：Adapter、Bus 和设备对象由 `EncosDriverManager` 统一创建、注册和销毁。

## 二、层级架构

![EncosDriver 整体架构](diagrams/arch.drawio.svg)

### 2.1 API 与对象管理层

应用通过 `MakeAdapter()` 创建通信适配器，再从 Adapter 获取 Bus，并从 Bus 获取或扫描 Motor。`EncosDriverManager` 位于公开对象体系背后，负责对象所有权、设备注册、接收路由以及销毁期间的并发保护。

调用方获得的 Adapter、Bus 和 Motor 均为非拥有指针，不应自行释放。这样的集中式所有权可以保证接收线程不会把消息投递给已经销毁的设备。

### 2.2 设备控制层

`Motor` 是主要的控制语义入口，提供以下控制模式：

| 控制模式 | 接口 | 主要输入 |
|---|---|---|
| 力位混合控制 | `PVTControl` | Kp、Kd、位置、速度、扭矩 |
| 位置控制 | `PosControl` | 目标位置、速度限制、电流限制 |
| 速度控制 | `SpdControl` | 目标速度、电流限制 |
| 电流控制 | `CurControl` | 目标电流 |
| 扭矩控制 | `TorControl` | 目标扭矩 |
| 停止与制动 | `Stop`、`Brake` | 停止方式、制动电流或抱闸状态（`Brake` 仅旧版固件可用） |

该层完成单位换算、量程限制和位域编码，将控制参数转换为 CAN ID 加 8 字节数据区的业务报文。收到反馈后，它执行反馈解码、状态过滤、缓存更新、同步等待者唤醒以及状态回调。

电机固件存在新旧两版 CAN 协议：驱动在构造每个电机时发送一帧固件版本查询（0x32），把结果记入 `MotorProperties::fw_version`（`0` 表示旧版固件或不支持该查询），并据此选择温度解码、故障码映射、`Stop`/`Brake` 语义与速度/位置环增益倍率。这条分支只依赖该字段，不依赖调用方显式配置。

除 Motor 外，Bus 也可承载 Battery、IMU、PMS 等设备。它们复用相同的消息提交和 ID 路由机制，但各自负责自身的数据编解码。

### 2.3 Bus 与消息路由层

`Bus` 表示一条逻辑 CAN 总线，是设备与 Adapter 之间的边界。它主要负责：

- 创建、查询和扫描总线上的设备；
- 为设备发送通道补充 `bus_idx`；
- 在软同步模式下聚合同一 Bus 的待发消息；
- 保存尚未注册路由的未知 ID 报文，供扫描和总线级协议处理。

UsbSerial 只提供索引为 0 的单条 Bus。EtherCAT 网关可包含多个从站，每个从站又可暴露多条 CAN Bus；系统使用组合索引表示它们：

```text
bus_idx = (slave_idx << 16) | (bus_idx_in_slave & 0xFF)
```

接收时，`BaseAdapter::OnMessage()` 将消息交给管理器。管理器按 Adapter、Bus 索引和 CAN ID 查找路由：已注册消息进入对应 Motor 或外设，未匹配消息进入 Bus 的未知消息邮箱。

### 2.4 Adapter 与插件层

`BaseAdapter` 定义统一的发送、批量发送、同步批次发送和接收入口。具体插件只处理传输差异：

- EtherCAT 插件把多条 CAN 数据报放入周期 PDO 槽位；
- UsbSerial 插件给单条 CAN 数据报增加串口帧头、长度和校验和。

因此，插件切换不会改变 Motor 控制报文的含义。EtherCAT 的不同主站实现共享同一套 CAN-over-EtherCAT PDO 编解码规则，本章统一称为 EtherCAT 插件。

### 2.5 设备插件层

除适配器插件外，系统支持以独立 `.so` 提供**外部设备插件**，用于接入电机之外的简单设备或实现总线级协议消费者。

插件由 `MakeDeviceDriver()` 导出 `DeviceDriverDescriptorV1`（通过 C linkage 入口导出），核心把它翻译为既有的 `DeviceRecipe`，因此外部设备复用与内置设备完全相同的生命周期引擎：管理器去重、路由发布与失败回滚、operation gate 在飞保护、以及 Bus/Adapter 级联删除。路由配置以 `const char*` 传递，但设备创建入口接收 `DeviceCreateContext`，其中包含 `std::string`、`std::function` 和日志对象。宿主与插件必须使用兼容的 C++ ABI、标准库及相关依赖；导出符号采用 C linkage 并不意味着完整接口是可跨工具链的 C ABI。

**两层接口**：描述符接口之上提供 header-only 的现代 C++ 包装层（`include/device/device_plugin_builder.h`）。插件作者只面对 `nlohmann::json`、lambda 与 `std::unique_ptr`，包装层负责解析配置串、把 `create` 抛出的异常转为构造失败，并生成适配描述符函数指针的静态 trampoline。一个 `.so` 只导出一个设备类型。

**配置与身份**：宿主入口为 `Bus::GetDevice(type, config)` / `EncosDriverManager::CreateDevice(bus, type, config)`，`config` 为 `nlohmann::json`（未传入时为空对象）。设备不携带索引语义；身份为 `(bus, type, config)`——配置规范化后相等才复用既有实例，配置不同即创建独立实例，各自持有独立路由与生命周期。

**整总线认领**：声明 `kDeviceCapabilityClaimBus` 能力位并在 `fill_route_ids` 中返回整总线标识符 `kDeviceClaimBusRouteId`（`UINT32_MAX`，落在 29 位扩展帧 ID 空间之外）的设备，会成为所在总线的兜底接收者，接收所有未被其它设备路由命中的帧以及未命中路由的系统帧 `0x7FF`。精确路由优先，认领不独占（未命中帧仍进入未知邮箱，扫描语义不变），同一总线至多一个认领设备。

**发现与加载**：与适配器插件共用同一扁平插件目录，按文件名后缀 `<Type>Device.so` 与导出符号 `MakeDeviceDriver` 双重判别；静态构建模式改用生成的设备静态注册表。

- **适配器扩展配置**：`MakeAdapter` 的可选 `extend` 参数采用标准化信封——顶层键为全部总线的公共参数，保留键 `buses` 按总线覆盖；生效参数按「插件默认值 ← 公共参数 ← 该总线覆盖」三层字段级合并。信封解析与合并由 `include/adapter/adapter_extend.h` 单一实现。总线级配置在 `MakeAdapter` 时即已齐备；已存在实例的**总线级增量配置**经 `BaseAdapter::UpdateBusExtend`（只认 `buses`、不做跨总线回滚）在运行期下发。`BaseAdapter::GetBus` 仍保持非虚、签名不变。

**平台边界**：设备插件能力面在全部平台无条件可用，包括 Emscripten/wasm（wasm 强制静态模式，设备类型经生成的静态注册表提供）。JSON（`nlohmann/json`）以单头文件形式随仓库提供（`include/external/json.hpp`），不依赖系统包。

## 三、控制逻辑

### 3.1 初始化流程

典型初始化顺序如下：

1. 创建 Adapter 并打开对应物理接口。
2. 获取或枚举 Bus。
3. 扫描电机，或按已知 ID 和型号创建 Motor。
4. 完成参数读取、量程初始化及其他需要同步应答的配置。
5. 如需周期批量控制，再启用 Bus 或 Adapter 的软同步模式。

电机初始化、参数读写、扫描及 ID 管理请求不受软同步限制，可以在开启软同步后执行。Battery、Glove 和自定义 Device 的既有发送策略保持不变。

### 3.2 命令下发与反馈回传

![控制命令与反馈数据流](diagrams/control_command_feedback_flow.svg)

控制接口首先把 SI 单位的目标值限制在当前电机量程内，再编码进业务 CAN 数据报。数据报经 Bus 补充逻辑总线索引后提交给 Adapter，插件随后选择对应的物理封装并发送。

接收方向执行完全相反的过程：插件先从 PDO 或串口字节流中还原 CAN 数据报，Adapter 再按 Bus 与 CAN ID 分发，最终由 Motor 解码成位置、速度、电流、温度和错误状态等上层数据。

### 3.3 直接发送与软同步

默认情况下，控制报文在生成后立即提交给 Adapter。该方式链路短、使用简单，适合普通控制和初始化操作。

启用 `SetSyncMode(true)` 后，五类电机运动控制（PVT、位置、速度、电流、扭矩）报文先保留在 Bus 的发送队列中，直到调用 `Commit()` 才作为一个批次交给 Adapter。IMU、PMS 和电机非 control 指令（包括 Stop、Brake）直接提交，不触发 commit，也不清空已暂存的控制消息。Battery、Glove 和自定义 Device 保持既有策略。软同步用于保留控制批次边界，但有两个重要限制：

- `Commit()` 返回只表示 Adapter 已接收该批次，不表示物理链路已经发出，也不表示电机已经执行；
- EtherCAT 插件仍按自身周期发送，UsbSerial 插件仍按串口发送机制工作。

EtherCAT 在每个 commit 内先利用之前即时消息所在帧的对应 Bus 空槽，已有槽位不会被同 ID 新消息覆盖。随后封闭该 Bus 的批次，保留同一 Bus 上不同同步批次的边界，避免它们被合并进同一底层输出包；不同 Bus 的消息仍可共享空闲 PDO 槽位。软同步不保证所有命令送达：EtherCAT 待发帧超过 4 帧时保留最新 PDO 及其所需的前序分片，详见 [EtherCAT 协议](ethercat_protocol.md)。

普通电机响应和 ACK 的主机等待时限为 200ms，固件版本探测保留 100ms；电机内部通信看门狗由 `SetCanTimeout` 单独设置。

### 3.4 反馈消费方式

控制层支持三种反馈使用方式：

| 方式 | 行为 | 适用场景 |
|---|---|---|
| 同步应答 | 控制调用等待匹配反馈后返回 | 低频配置、需要确认本次结果 |
| 异步回调 | 控制调用立即返回，反馈由 `SetOnStatus()` 通知 | 高频控制与事件驱动处理 |
| 状态轮询 | 控制调用立即返回，之后通过 `GetStatus()` 读取缓存 | 控制循环与状态读取解耦 |

Motor 收到有效反馈后会先更新状态缓存及生命周期，再唤醒匹配的同步等待者，最后触发状态回调。回调运行在 Adapter 的接收线程中，应保持短小且不可阻塞。

## 四、统一 CAN 数据报

CAN 是控制系统的标准业务协议。EtherCAT 和 UsbSerial 只是其包装层，不修改 ID 与 8 字节数据区内的电机协议。

库内使用 `MotorMessage` 表示一条带逻辑 Bus 的消息，其中 `MotorPackMsg` 是紧凑 CAN 报文：

| 字段 | 大小 | 说明 |
|---|---:|---|
| `bus_idx` | 进程内整型 | 逻辑 Bus 路由信息，不属于物理 CAN 帧 |
| `id` | 4 字节 | CAN 标识符，可表达标准帧或扩展帧 ID |
| `frame_flags` | 1 字节 | 标准/扩展、CAN FD、RTR 等帧属性 |
| `len` | 1 字节 | `data` 中的有效字节数，范围为 0～8 |
| `data` | 8 字节 | 电机控制命令或设备反馈数据 |

`MotorPackMsg` 的打包大小为 14 字节。这里的 14 字节是库内及包装协议使用的记录格式，并不表示经典 CAN 物理帧具有 14 字节载荷；真正的业务载荷仍是最多 8 字节。

## 五、EtherCAT 插件通信协议

### 5.1 协议定位

EtherCAT 插件实现 CAN over EtherCAT：主站与 EtherCAT-CAN 网关之间通过周期 PDO 交换一组 CAN 数据报，网关再在对应 CAN Bus 上发送或接收这些报文。

```text
MotorPackMsg[] → EtherCAT 输出 PDO → EtherCAT-CAN 网关 → CAN Bus
CAN Bus → EtherCAT-CAN 网关 → EtherCAT 输入 PDO → MotorPackMsg[]
```

所有 EtherCAT 主站实现共用相同的 PDO 分类、槽位打包和输入解码逻辑，因此它们之间的区别仅在主站驱动与平台接入，不在电机通信协议。

### 5.2 PDO 槽位

每个 CAN 槽位直接保存一条 14 字节 `MotorPackMsg`：

| 偏移 | 大小 | 内容 |
|---:|---:|---|
| 0 | 4 字节 | CAN ID |
| 4 | 1 字节 | 帧属性 |
| 5 | 1 字节 | 有效数据长度 |
| 6 | 8 字节 | CAN 数据区 |

从站的 PDO 大小决定其 Bus 数量与每条 Bus 的槽位数。当前公共编解码层支持以下布局：

| PDO 类型 | Bus 数 | 每条 Bus 每周期槽位数 | 附加字段 |
|---|---:|---:|---|
| 经典 CAN 双 Bus | 2 | 3 | 报文数量、扩展帧标志 |
| 经典 CAN 八 Bus | 8 | 3 | 报文数量、扩展帧标志、保留字节 |
| 八 Bus 网关 | 8 | 8 | 无 |
| 八 Bus 十槽网关 | 8 | 10 | 无 |
| 三 Bus 网关 | 3 | 8 | 无 |
| 手套从站 | 5 | 10 | 无 |

发送时，系统根据组合 `bus_idx` 找到从站及从站内 Bus，再将 CAN 数据报写入该 Bus 的空闲槽位；单个周期容纳不下的消息会进入后续输出帧。接收时，槽位所在位置反推出 Bus，`len == 0` 的空槽位会被忽略。

EtherCAT 的作用是批量、周期性搬运 CAN 数据报。电机看到的仍是原始 CAN ID 与数据，上层也只接收还原后的 CAN 数据报。

## 六、UsbSerial 插件通信协议

### 6.1 协议定位

UsbSerial 插件实现 CAN over Serial：每条 CAN 数据报独立封装为一个串口帧，通过 115200 baud 串口发送。插件只提供一条逻辑 Bus，索引固定为 0。

### 6.2 标准 ID 帧

标准 CAN ID 使用 2 字节大端序编码：

| 字段 | 大小 | 说明 |
|---|---:|---|
| 帧头 | 1 字节 | 固定为 `0xAA` |
| CAN ID | 2 字节 | 高字节在前 |
| 总长度 | 1 字节 | 从帧头到校验和的总字节数 |
| 数据 | 0～8 字节 | CAN 数据区 |
| 校验和 | 1 字节 | 前面所有字节累加和的低 8 位 |

若有效数据长度为 `N`，标准 ID 串口帧总长度为 `N + 5`。

### 6.3 扩展 ID 帧

扩展 CAN ID 使用 4 字节大端序编码：

| 字段 | 大小 | 说明 |
|---|---:|---|
| 帧头 | 1 字节 | 固定为 `0xBB` |
| CAN ID | 4 字节 | 最高字节在前 |
| 总长度 | 1 字节 | 从帧头到校验和的总字节数 |
| 数据 | 0～8 字节 | CAN 数据区 |
| 校验和 | 1 字节 | 前面所有字节累加和的低 8 位 |

若有效数据长度为 `N`，扩展 ID 串口帧总长度为 `N + 7`。

串口层通过接收回调交付字节，插件从字节流中搜索 `0xAA` 或 `0xBB`，读取总长度，等待完整帧并验证校验和。校验通过后，插件还原 CAN ID、扩展帧属性、有效长度和最多 8 字节数据，再交给统一路由层。三平台的线程、JS 桥、发送同步和关闭流程统一由 `plugins/adapter/utils/serialPort` 管理，UsbSerial 本身不再包含平台实现。

每次发送独立写出一条串口帧，不合并查询、不自动重发；短写仅续写尚未提交的字节。发送不等待业务应答，允许多个请求在途。协议编解码共用，I/O 按平台选择：Linux 使用非阻塞串口与 `poll`，Windows 使用 Overlapped I/O，Emscripten 使用 Web Serial Streams。原生接收不等待缓冲区填满，也不占用发送锁；发送背压预算为 100 ms，Windows 取消后还需等待驱动完成取消。浏览器使用有界异步发送队列，不承诺同样的同步超时。原生接收线程保留优先级 50 设置调用，失败时警告并继续；Windows 使用 `SetThreadPriority`，优先级参数 50 映射为 `THREAD_PRIORITY_HIGHEST`。开发环境测试在进程外屏蔽实际优先级调用，不改变产品行为。

Linux 关闭时通过唤醒管道取消读写等待；Windows 使用取消事件与 `CancelIoEx`。原生平台等待接收线程退出及发送锁释放后再销毁串口。浏览器同步解除 C++ 回调绑定，再异步取消流、释放锁并关闭端口。这里的 115200 是串口配置值；USB CDC 固件实际传输速率取决于设备实现。串口封装只携带标准/扩展 ID 信息，不携带 CAN FD 标志，因而上层显示的 `CanFD=false` 不能用于判断设备侧物理总线是否工作在 CAN FD 模式。平台实现与 Web Serial 桥接接口见源码目录 `plugins/adapter/utils/serialPort/`；浏览器先通过同一 WASM 模块的 `webSerial.requestPort()` 获取 `webserial:<id>` 连接名，再将其传给 `MakeAdapter("UsbSerial", ...)`。

## 七、架构边界总结

从控制系统角度看，稳定的协议边界位于 `MotorPackMsg`：

- Motor 决定 CAN ID 和 8 字节数据区的控制含义；
- Bus 决定消息属于哪条逻辑 CAN 总线；
- Adapter 决定消息如何提交、批量和接收；
- EtherCAT 与 UsbSerial 插件决定 CAN 数据报如何在各自链路中封装；
- 接收路径最终必须还原出同样的 CAN ID、帧属性、有效长度和数据区。

这种边界使同一套控制逻辑可以在 EtherCAT 网关与 USB 转 CAN 设备之间复用，新增传输插件时也无需修改电机控制协议。
