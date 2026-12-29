# EthernetUdp

通过系统 IPv4/UDP 连接网关。Linux 使用非阻塞 socket，Windows 使用 Winsock。Linux 上的 [Ethernet](../ethernet/README.md) 仍使用 AF_XDP，初始化失败会直接报错。Windows 上两种名称都使用同一 UDP 后端。

## 构建

Linux 需要项目基础依赖、pkg-config 和 libsystemd-dev。仅构建本插件无需 libxdp、libbpf、BPF Clang 或 XDP broker。

```sh
cmake -S . -B build-udp -DENCOS_PLUGINS_LIST=ethernetUdp
cmake --build build-udp -j
```

同时构建两者用 `'-DENCOS_PLUGINS_LIST=ethernet;ethernetUdp'`。静态模式加 `-DENCOS_STATIC_MODE=ON -DENCOS_ENABLE_INSTALL=OFF`。Windows 动态部署将 EthernetUdpPlugin.dll 和共用 EthernetNetworkHelperExecutable.exe 放在插件目录。

## 接口

```cpp
auto names = encos::GetAvailableInterface("EthernetUdp");
auto* adapter = encos::MakeAdapter("EthernetUdp", "eth0");
auto buses = adapter->GetBuses();
auto* bus = adapter->GetBus(9, 1);  // 192.168.100.10 的 CAN1
// 所有使用者退出后释放
encos::DeleteAdapter(adapter);
```

枚举网卡不发包。创建时通过 UDP 5001 发现及管理从站，数据默认使用 UDP 5000。支持历史直连形式 `eth0@192.168.100.10,5000`，直连时使用单站索引。通道数由各网关握手确定，范围为 1–8。协议协商、CAN 位时序、统计、心跳及增量更新与 Ethernet 共用。UDP 不保证可靠送达。

同一进程内同名接口只允许相同插件类型复用。切换类型先销毁旧适配器及其子对象，并留出网关单客户端租约过期时间。不同连接串可能指向同一物理网卡，请避免并行操作同一网关。

## Linux 权限和时间戳

- 已配置 192.168.100.254/24 的专用网卡可直接收发，不要求网络特权或调整 RX 队列。网卡未配置时可由 NetworkManager 创建临时连接。未托管的专用接口支持显式 `host_network_exclusive`，详见 [Ethernet 网卡配置](../ethernet/README.md)。
- 独占配网和 TSN 门控由 EthernetNetworkHelperExecutable 处理，需要 CAP_NET_ADMIN。静态模式由进程直接执行。门控通过适配器级 `tsn.enabled` 启用，显式 false 会核实门控已关闭。
- `tsn.sample_every` 为正时启用 PIN 采样，需要 EMR2、支持硬件时间戳的网卡、PHC 访问及受信任的 EthernetPinClockExecutable（CAP_NET_ADMIN、CAP_NET_RAW）。可与门控分开或同时使用。所请求功能不可用时返回错误。普通 UDP 通信无需这些能力。Windows 不支持启用门控或 PIN。
- T7 为用户态取到该数据报后、解码前的单调时钟读数，包含内核网络栈排队时间。比较延迟时须注明使用的后端。实时调度及锁页失败只记录警告。
