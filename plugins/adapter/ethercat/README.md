# Ethercat 插件

Linux 和 Windows 均使用 `Ethercat`，不再注册 `EthercatWindows`。
原连接串 `EthercatWindows:网卡名:...` 需改为 `Ethercat:网卡名:...`，
构建选项中的 `ethercatWindows` 需改为 `ethercat`。

- `ethercat_adapter.*`：适配器、循环线程和线程优先级。
- `ethercat_handle.*`：SOEM 从站配置、PDO 交换、OP/WKC 检查及断线恢复。
- `transport/linux/`：动态模式通过 fd broker 获取原始套接字；静态模式直接 `ecx_init`。
- `transport/windows/`：将网卡友好名称或 GUID 转为 pcap 设备名，调用 `ecx_init`；也接受完整 pcap 设备名。
- `../utils/ethercatBase/`：与 EthercatIGH 共用的 PDO 编解码、发送队列。

Windows 使用 SOEM 抓包后端，需要提供对应抓包驱动和运行库。
Linux 和 Windows 使用相同的故障恢复策略。主动停止后，恢复逻辑不会重新启动通信。

旧插件目录应移除此前安装的 `EthercatWindowsPlugin.dll`，避免动态目录扫描发现旧二进制。

测试：常规 `ENCOS_BUILD_TESTS=ON` 覆盖恢复、PDO、发现测试，以及 Windows 下的
`EthercatPluginSmoke`。

## PDO 周期与状态监测

创建适配器时在 `extend.buses` 下按物理通道指定 `slots`，例如 `{"buses":{"0:2":{"slots":6}}}`。
动态 8CAN 在启动和重连时将 CAN2 设为 6 槽，其余通道按默认 10 槽处理。每站至少启用一条通道。
固定 8CAN 仅接受与固件槽数一致的配置。详见[启动配置和主站限制](../../../docs/plugin.md#8can-动态-pdo-槽位)。

以动态网关原先每路 6 槽为例，区分板上当前映射与适配器持有的目标槽数。

| 事件 | 结果 |
|---|---|
| 只断开网线，网关持续供电，主站尚未重新配置 | 板上保留每路 6 槽 |
| 网关重启，主站尚未连接 | 当前固件的自定义映射只保存在 RAM，启动时恢复每路 10 槽 |
| 原适配器检测到故障并完成整网重建 | 复用创建适配器时的目标，每路恢复 6 槽 |
| 重新创建适配器，未指定任何 `slots` | 目标为每路 10 槽 |

主站在 PRE-OP 读取双向映射，逐通道与目标比较。匹配时跳过写入，有差异时才下发并回读。
正常 OP 运行期间不轮询映射，也不周期性读取 AL 状态。

映射确认后，由 SOEM 的 `ecx_config_map_group()` 建立整网 IOmap。
SOEM 负责 SM、FMMU、LRW 和分段，数据报可跨越槽位边界。驱动校验各站映射长度，
复核双向分配表、映射计数和 SM 方向，用 `outputsWKC * 2 + inputsWKC` 计算期望 WKC。
进入 OP 前完成看门狗和 CAN 时序配置。周期线程完成优先级设置和内存准备后，
再发送空输出、请求 OP，并在等待 OP 时持续交换 PDO。启动和重建后都要确认全站 OP
和新一轮有效 WKC，才能接收业务发送请求。

PDO 使用单调时钟的固定节点 `t₀+nT`。准备好调用 SOEM 发送时，距离最近节点的延迟
不超过 `min(T/10, 100 µs)` 即可发送，包含边界。线程晚醒、上轮工作超时和等待提交锁适用同一规则。
1 ms 周期下，1.100 ms 可发第一拍，1.101 ms 等到 2 ms；2.030 ms 准备好则只发第二拍。
迟到后继续沿原始节点调度。提交和网卡实际发包之间还可能发生操作系统抢占。

每个有效节点最多提交一帧。已从共享队列取出的待发帧在跳拍后保留至下一有效节点；
其后的提交继续按原有规则打包和裁剪。通信代次失效时同时清空已准备帧及队列。跨周期 CAN FD
只在首片实际发送后的紧邻节点、且在两周期期限内发送尾片，过期时只丢弃对应通道的续片。

所有 SOEM 网络在周期线程首次交换前调用一次 `CheckState()`。此后每拍校验 PDO WKC。
主站已确认 OP、WKC 有效、`docheckstate` 未置位且输出间隔未超限时，驱动不会因经过 50 ms 再次读取 AL 状态。
当前 SOEM 的过程数据接收路径不会根据 AL 变化自动置位 `docheckstate`。
如果从站的 AL 状态发生变化，但 WKC 仍然有效且没有其他触发条件，驱动无法主动发现该变化。

主站尚未确认 OP 或 `docheckstate` 置位时，距上次检查结束满 50 ms 即可复查。PDO WKC 无效时，
把下次检查提前到下一轮，发送间隔达到看门狗预算时立即安排诊断。诊断在周期线程上同步执行，
耗时超出发送容差时仍按固定节点跳拍。

含 8CAN 的网络出现一次无效 WKC 就暂停业务并清空旧提交和分片。若诊断无法确认全站 OP
和预期站数，或连续 20 次 WKC 无效，主站会回到 PRE-OP 重建整网映射，重新核对各站身份
和槽位。整网重建失败后按 500 ms 间隔重试。恢复业务前必须确认全站 OP 和新一轮空输出
PDO 交换的有效 WKC。无 8CAN 的网络保留原有的逐站恢复流程和每 100 次交换内 20 次坏 WKC
的降级阈值。

对有输出的从站，目标周期必须短于 `watchdog_timeout_ms`（默认 100 ms）。主站按 SOEM
发送入口的单调时钟估算间隔，达到该预算就清空旧命令和分片，暂停业务并重新核验
AL 状态和空输出交换的 WKC。纯输入从站没有输出看门狗。
该检查只能在主站线程恢复运行后执行，无法替代从站看门狗或保证网线上两帧的最大间隔。

跳拍日志每秒最多记录一次，给出本次及累计跳过的节点数、已剔除的尾片槽数和最近一次交换的各段耗时。
看门狗超期单独记录。`start_delay` 为进入最近一次发送准备时相对目标节点的延迟，时间单位为 µs。`prepare` 包含取帧和输出拷贝，
`SOEM` 包含过程数据收发及相关观测钩子，其余字段分别记录解码、同步回调和时序更新。
接收回调运行在周期线程上，应避免阻塞和文件写入。从该线程同步调用本适配器的
`UpdateBusExtend` 会立即抛出异常，请在其他线程发起更新。

## 原生映射的离线验证

Linux 的 `EthercatNativeMappingTests` 仅替换网卡层三个收发入口。测试运行仓库锁定的 SOEM 2.0.0
（`9faad83`）的初始化、CoE 上传、过程数据映射和周期收发函数。模拟从站按实际写入的 FMMU
响应，逐字节核对输入、输出和缓冲区末尾保护字节。下表给出单站 LRW 的模拟结果，长度含 SOEM
追加的 1 B 邮箱状态，不含以太网、数据报头和时钟数据报。

| 每路槽数 | 单方向 PDO 字节数 | LRW 载荷字节数，按发送顺序 | 原生期望 / 模拟实收 WKC |
|---:|---:|---|---:|
| 4 | 448 | 897 | 3 / 3 |
| 6 | 672 | 1345 | 3 / 3 |
| 10 | 1120 | 1120、1121 | 3 / 3 |
| 20 | 2240 | 1466、1486、1486、43 | 7 / 7 |

这些长度来自当前版本的 `ecx_config_map_group`，驱动没有写死分段边界。
升级 SOEM 时可运行 `ctest --test-dir build -R EthercatNativeMapping --output-on-failure` 复核。
实际固件能否正确处理跨帧槽位，需要另做实机抓包和零力矩收发验证。

### 保留的 SOEM 依赖及原因

- **重复身份站点**。`ec_config.c` 的 `ecx_lookup_prev_sii` 按厂商、产品、版本复用首站的
  SM 和 LRW 标志。旧十槽站在前时，动态 Rev2 的 SM3 会从 `0x2B40` 变成 `0x1E20`。
  `ethercat_gateway.cc` 仅对重复身份网关调用 `ecx_siiSM`、`ecx_siiSMnext` 核对起点，
  用 `ecx_siifind` 和 `ecx_siigetbyte` 补回本站禁止 LRW 的声明。没有直接写入映射寄存器。
- **过程数据组**。只读组 0 的 `nsegments`、`Isegment`、`Ioffset`、`IOsegment`、`blockLRW`
  和 `hasdc`，检查收发缓冲区数量及首条 LRD 的空间。`ec_main.c` 在第一条 LRD 后追加
  20 B 时钟数据报。单站总计 105 槽且硬件禁止 LRW 时，首条 LRD 为 1470 B，超过启用 DC 后
  的 1466 B 上限。驱动在发出过程数据前报错，保留用户的周期和槽数。
- **WKC**。`ec_config.c` 的 `ecx_config_create_mbxstatus_mappings` 仅为没有输入的站额外计数。
  若输入和邮箱分帧，实际计数可能更高。例如总计 105 槽、允许 LRW 时，原生期望 5，模拟实收 6。
  以原生期望为下限，含网关的网络还记录本次映射在 OP 确认的计数，后续计数下降即暂停业务。
  首次确认前无法仅凭总 WKC 区分各站贡献。
- **启动与恢复**。通过 `manualstatechange` 控制 SAFE-OP 和 OP 的先后顺序，使用 `CoEdetails`
  关闭分段 Complete Access，使 SOEM 按单个子索引读取。通过 `ecx_poperror` 记录 SDO 中止码。
  `ecx_readstate` 快速路径允许响应站数大于预期。含 8CAN 时，启动及异常诊断再用一次
  `ecx_BRD` 核对准确站数和 OP 状态，重新发现前也会先核对站数。
- **看门狗**。原有 `ecx_FPRD`、`ecx_FPWR` 读写看门狗和输出 SM 的触发位。
  `SMflags`、`userdata` 和 `PO2SOconfig` 保证重新配置时恢复看门狗。
- **端口与资源**。Linux 动态插件继续使用 fd broker 交付的套接字，初始化 SOEM 端口、互斥锁、
  缓冲区指针和邮箱池。重新发现及关闭时销毁 `mbxtxqueue.mbxmutex`，避免重复初始化泄漏。

## 以前的跨平台合并验证

- Linux 动态构建通过；插件测试 160 项通过，2 项 vcan 测试因无虚拟接口跳过。
- Linux 静态构建通过；独立恢复/PDO 测试 36 项全部通过。
- Windows MinGW 交叉编译通过；Wine 下 `EthercatPluginSmoke` 通过，覆盖插件枚举、
  网卡枚举和无效接口构造失败后的正常退出；DLL 加载、入口检查与卸载也通过。
- Windows 独立 GoogleTest 程序在当前 Wine 环境中启动后重复报告运行库临界区等待，
  30 秒超时且没有测试结果输出；不能据此宣称 Windows 恢复测试通过。
- 未进行本次改动的 Windows 原生系统或 EtherCAT 真机通信测试。

日志：`build/ethercat-merge-*.log`、`build-windows/ethercat-merge-*.log`；
静态验证目录：`/tmp/encos-ethercat-static`。
