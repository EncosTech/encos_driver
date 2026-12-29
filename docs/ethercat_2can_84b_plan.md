# EtherCAT 2CAN 无头 PDO 更新计划

目标是让 SOEM（Linux、Windows）和 IGH 按从站自动识别新版 2CAN，允许新旧网关在同一条 EtherCAT 链路上工作。保持 Bus 编号、上层 API、用户配置和队列策略不变。

## 线格式与兼容性

按收发两个方向都只删除 `motor_num` 和 `can_ide` 各 1 B 制定计划。联调时用新固件的 ESI 或实际 PDO 映射核对这项假设，尤其是输入长度和槽位顺序。

| 布局 | 每方向长度 | 头部 | Bus 0 三个槽起点 | Bus 1 三个槽起点 |
| --- | ---: | --- | --- | --- |
| 现有 2CAN | 86 B | 数量、扩展帧标志 | 2、16、30 | 44、58、72 |
| 新增 2CAN | 84 B | 无 | 0、14、28 | 42、56、70 |

偏移从 0 开始。每个槽保持 14 B，依次为 4 B CAN ID、1 B 帧标志、1 B 长度、8 B 数据。新版直接从首个 ID 开始，不读写数量和全局标志。沿用经典 CAN 的空槽与长度规则，接收时跳过长度为 0 或大于 8 的槽，保留同 ID 的多条反馈。无头布局不启用 CAN FD 分片。

## 实施顺序

1. [x] **先固定字节级测试。** 在 [插件测试](../plugins/adapter/utils/ethercatBase/test/ethercat_base_handle_test.cc) 中手工构造输入字节并独立比对输出。对同一批消息，要求新版 84 B 与旧版去掉前 2 B 后逐字节相同。另在 [基础测试](../tests/ethercat_base_handle_test.cc) 覆盖混合拓扑和旧版行为。
2. [x] **增加共享编解码。** 在 [ethercat_base_handle.h](../plugins/adapter/utils/ethercatBase/ethercat_base_handle.h) 中新增只有 6 个 `EthercatCanSlot` 的独立类型和 `SlaveFormat` 枚举值，静态断言大小为 84 B、首槽偏移为 0。保留旧结构和 86 B 断言。在 [ethercat_base_handle.cc](../plugins/adapter/utils/ethercatBase/ethercat_base_handle.cc) 中增加 `PacketTraits`，指定 2 路、每路 3 槽、`kHasMotorNum = false`。接入分类、发送模板和 `DecodePacketInputs`。
3. [x] **检查 SOEM 收发边界。** [SOEM 句柄](../plugins/adapter/ethercat/ethercat_handle.cc) 已传入 `Obytes` 和 `Ibytes`。共享分类器对实测输出/输入为 84/84 和 86/86 的从站分别选择新旧布局。长度不匹配时记录警告，保留从站位置并暴露零条 Bus。保留仅传输出长度的旧版测试入口，将未传输入长度与实测输入为 0 区分开。用 [模拟从站](../plugins/adapter/ethercat/test/ethercat_recovery_test.cc) 验证短输入不解码、空周期清零、相邻从站数据不受影响。
4. [x] **适配 IGH 默认映射。** [IGH 句柄](../plugins/adapter/ethercatIGH/ethercat_igh_handle.cc) 原先只为 420 B 查询双向连续映射。将这部分检查和 [偏移存储](../plugins/adapter/ethercatIGH/ethercat_igh_handle.h) 改为按布局长度复用。对 84 B 和 86 B 候选都读取实际输入位数，避免把 86/84 误识别为旧版。新版要求输入、输出各有一个承载 PDO 的同步管理器，每方向恰好 672 bit。按位置注册首条目，检查两个方向的 domain 边界。写出、读取、清零均按 84 B 操作，跳过旧版带头的条目注册与头字段写入。保留 420 B 的分片处理及旧版 86 B 映射。
5. [x] **同步文档并回归。** 更新 [协议说明](ethercat_protocol.md)、[日志说明](logging.md) 和 [拓扑识别规范](../openspec/specs/transport-plugins/spec.md)，明确只有带头布局维护数量字段。执行下列验证并记录实机测试状态。

## 验收

- [x] **字节与容量**　首槽用低两字节均非零的 ID 检查头部覆盖，验证第二路独立发送、末槽写到字节 83、扩展帧标志、空槽和重复 ID。单路第 4 条进入下一周期，超过 8 B 的数据不分片。
- [x] **拓扑与边界**　84 B、未知从站、86 B 混接时 Bus 数依次为 2、0、2。覆盖 84/86、86/84、84/0 和 83/83。用模拟 IGH 映射验证 671 bit 不得向上取整为 84 B，查询失败或越界时不访问无效区域。在 84 B 区域前后放置哨兵字节，验证写入和清零均不越界。旧版计数和其他布局的既有用例通过。
- [x] **构建与自动化**　在启用 SOEM、IGH 和测试的 Linux 构建中运行以下命令。

```sh
cmake -S . -B build -DENCOS_BUILD_TESTS=ON
cmake --build build -j
ctest --test-dir build --output-on-failure -R 'Ethercat|EtherCAT'
cmake --build build --target format-check
cmake --build build --target tidy
```

- [ ] **台架联调**　在隔离的 CAN 回环台架上分别用 SOEM 和 IGH 核对实际映射、OP 状态和工作计数器（WKC），验证两路收发、停止发送后无残留、旧网关混接和重新连接。记录固件版本与抓包结果。

## 2026-12-18 验证记录

- Linux 构建、`format-check` 和 `tidy` 通过。122 项 EtherCAT 测试全部通过。全仓 905 项测试中，902 项通过，3 项因虚拟 CAN 接口初始化失败跳过。
- 4 项经典 CAN 测试通过 ASan 和 UBSan 检查。另用临时 IGH 模拟程序验证了 84 B 和 420 B 的收发、越界拒绝、清零以及新旧网关混接。
- Linux SOEM 实机初测发现 1 个 `Ethercat_To_CAN_Slave`（产品码 `0x00820013`，修订号 `0x00100005`）。寄存器读取 WKC 为 1，PRE_OP 请求 WKC 为 0。AL 状态持续为 INIT（`0x0001`），状态码为 `0x0000`，AL 事件寄存器为 `0x0011`。完整驱动请求 SAFE_OP 失败。尚未取得有效 PDO 映射，无法确认该板的固件布局。该板仍待复测。
- 换板后，Linux SOEM 识别到同型号、修订号 `0x00100004` 的从站。实读 RxPDO `0x1600` 与 TxPDO `0x1A00`，各 66 个条目、672 bit，逐项核对通过。两路输出对象为 `0x7000` 和 `0x7001`，输入对象为 `0x6000` 和 `0x6001`。两方向的六个 CAN ID 均位于字节 0、14、28、42、56、70。
- 以 1 kHz 全零输出运行 5,000 周期，重新连接后再运行 10,000 周期。两次均进入 OP，所有周期 WKC 均为 3，退出时回到 SAFE_OP，AL 状态码为 0。两路均未收到 CAN 帧，尚未验证 CAN 实际载荷、实机混接或 IGH 实机通信。尚未在 Windows 编译。
