# Ethernet 电机命令门控和 PIN 接收时间戳

## Linux Ethernet 会话

Linux 的 `Ethernet` 和 `EthernetUdp` 共用网卡级门控和 PIN 对时会话，多个网关和 RX 队列共用一套控制资源。前者通过 AF_XDP 队列 0 发送，后者通过内核 UDP 发送。门控按网关地址和端口分类，单 TX 队列网卡使用临时双队列 veth 调度背景流量。动态模式由具备 CAP_NET_ADMIN 的 `EthernetNetworkHelperExecutable` 管理门表，静态模式在当前进程中执行。

| 传入的配置 | 适配器行为 |
|---|---|
| 省略 `extend.tsn.enabled` | 跳过门表操作 |
| `enabled: true` | 安装门表并核对内核回读，在会话释放时清理 |
| `enabled: false` | 首次创建和复用都检查实际门表，占用或冲突时向调用方返回错误 |
| `sample_every: N`，N 为正整数 | 每 N 条下行 CAN 控制记录采样一次，用绑定同一网卡的独立控制套接字查询 PHC，打开本会话的对时 helper |

当前构建只读取适配器级 `extend.tsn`。省略配置时跳过门控和 PIN 采样，进程环境变量 `ENCOS_ETHERNET_TSN` 不再参与解析。

在 100 Mb/s 的 `igc` 网口上，PIN 采样会话会将默认动态中断合并临时改为固定 `rx-usecs 20`，以缩短 T6 到 T7，退出时若设置仍属本会话则恢复动态模式。

独立开启门控只需要网卡和内核支持相应的排队规则。启用八点采样需要硬件收发时间戳和 PHC。Driver 复用兼容的本机 gPTP 主时钟或启动自己的 `ptp4l`，通过管理套接字核对网口和 GM。回调的 `gm_valid` 每一位标识相应时间戳的换算结果，原始时钟域见 [EMR2 协议说明](emr2.md)。

PIN 时钟 broker 以调用者身份运行，使用 `CAP_NET_ADMIN` 和 `CAP_NET_RAW`。系统安装包设置这两项文件能力，并通过 udev 规则将 `/dev/ptpN` 设为 `0644`。如果缺少文件能力或当前网口 PHC 的读取权限，Driver 通过 Polkit 调用 broker 一次，为该可执行文件设置能力，只给当前设备节点补上读取位。这个授权命令不写 udev 规则，PIN 会话结束时也保留设备节点的读取权限。

Driver 自行启动的 `ptp4l` 使用硬件时间戳运行 gPTP 主时钟，以 `free_running` 模式跳过 PHC 写入。复用已有的系统 `ptp4l` 时，调用者还需要访问其读写管理套接字，以查询管理端口对应的网卡和硬件时间戳状态。

2026-12-04，RTL8125B 单发送队列与 HPM6E8Y V2 的 OTA v15 试运行验证了八点换算。开、关门控各向 CAN0 提交四条只读查询，均收到四条应答。每两帧采样一次，两组均仅上报 ID 2 和 4，四条回调的有效位均为 `0xff`，各自的八个时间点在同一 GM 下按序排列。以独立读取的网卡 PHC 复核 T1、T2、T7、T8，本次样本的最大绝对差值在门控开启时为 454 ns，关闭时为 36 ns。

同一台架在已确认的 v13 上验证了单发送队列的物理门控。测试将周期设为 100 ms，背景窗口在第 50 ms 打开。每种门控状态分别在周期第 10 ms 和第 65 ms 各发起六组查询，每组各含一条 AF_XDP 电机查询和一条经内核发送的背景查询。开启门控时，第 10 ms 发起的电机查询在周期第 10.616–10.916 ms 收到应答，背景报文在物理网口的出口时间戳为第 50.038–50.130 ms，对应网关应答在第 50.211–50.278 ms 抵达。关闭门控时，同一相位的背景报文在第 10.080–10.229 ms 发出。两种状态下，第 65 ms 发起的查询均在当期背景窗口内完成。

2026-12-05 在同一网口启用两个物理发送队列后，按上述窗口复测，开关门控各 12 组均收到匹配应答。开启时，物理网口根排队规则为 TAPRIO，第 10 ms 发起的电机查询在第 10.615–10.781 ms 收到应答，背景报文在第 50.015–50.118 ms 发出。关闭时，同一相位的背景报文在第 10.118–10.255 ms 发出。该轮门控测量通过。收尾时网关为 v13，原内核模块和 IP 已恢复，主机回绑 `r8169` 后等待物理链路超时，主机脚本以状态码 1 退出。

随后保持网关供电并挂起、唤醒电脑。09:15 连续三次复核，主机 `r8169` 均报告 100 Mb/s 全双工，网关 USB 管理口均报告 PIN 口 `LINK=1`。

## 早期 TSN 台架软件包的用法与测试

以下命令、服务路径、协议与性能数据对应 OTA 13 及当时的台架软件包。

面向 Linux 用户的系统包把 emcli、匹配的 Ethernet 插件和门控后台服务一起安装。主机门控 `--tsn` 和网关 PIN 接收时间戳 `--pin-rx` 可独立开关，默认均关闭。当时的台架使用 emcli 2.1.8 测试包及网关应用 1.1.1（OTA 13）。emcli 保留已发行的 4.3.3 原生核心依赖，Linux 系统包配套提供本次构建的 Ethernet 插件和 C++ 服务。

### 日常使用

在 Ubuntu amd64 安装包所在目录执行以下命令。

```bash
sudo apt install ./emcli_2.1.8_linux_amd64.deb
```

APT 安装声明的依赖，安装脚本启用 `encos-tsn.socket`，首次门控或测时请求会按需启动服务。普通本地活动会话可以直接运行以下命令。每行是一次独立运行，切换窗口时先用 Ctrl+C 结束上一次压测。

```bash
# 在八路模拟电机台架上，每毫秒发送一次。电机保护窗口 55%，背景门提前关闭 50 µs。
emcli stress Ethernet:enp3s0 --loop-period-ms 1 --tsn on --tsn-period-us 1000 --tsn-window-percent 55 --tsn-guard-us 50 --tsn-phase-us 250

# 把 55 改成 40。服务按新参数写入门表并从内核回读。
emcli stress Ethernet:enp3s0 --loop-period-ms 1 --tsn on --tsn-period-us 1000 --tsn-window-percent 40 --tsn-guard-us 50 --tsn-phase-us 250

# 关闭门控并运行相同业务。
emcli stress Ethernet:enp3s0 --loop-period-ms 1 --tsn off

# 保留旧硬件和普通网口的原有用法。
emcli stress Ethernet:enp3s0 --loop-period-ms 1
```

开启时看日志 `TSN_GATE verified`。两次运行分别应显示 `motor_window_bp=5500` 和 `4000`。如要独立检查，在命令运行期间读取 `tc -d qdisc show dev enp3s0`。最后一个占用该配置的命令退出时，服务清理它安装的门表和分类规则。两个同时运行的客户端可以共用相同配置；有其他持有者时改窗或显式关闭会报告冲突。省略 TSN 参数的命令沿用原发送路径。

门控使用主机的 `CLOCK_TAI`。仅用门控时，一个 emcli 进程即可，日常运行无需单独打开 `ptp4l` 或台架测量脚本。要从普通电机命令同时取样 PIN，在命令末尾加 `--pin-rx on --pin-sample-every 100`。在 `stress` 中加 `--measure-pin-latency` 可自动完成 gPTP 同步、订阅以及主机时钟换算。

### 1. 先看使用场景

| 目的 | 需要的组件 | 生效的结果 |
|---|---|---|
| 延用原有控制 | 原有 emcli 和插件即可 | 原有发现、CAN 位时序和控制命令照常使用 |
| 只看板子 PIN 何时收到命令 | 新插件、支持采样的 UDP/TSW 固件 | 指定采样间隔，按原 UDP 会话和序号返回 PIN 硬件接收时间 |
| 有其他 Ethernet 流量时保护电机指令 | Linux、新插件、专用以太网口、iproute2 的软件 TAPRIO、软件包自带的门控服务 | 电机 UDP 走内核发送队列，按网关地址和 UDP 端口分类，背景流量仅在其窗口放行 |
| 测电脑提交到 PIN 的单向时延 | Linux 系统包、提供硬件 PTP 的以太网口、支持 gPTP 和 PIN 报告的网关 | `stress --measure-pin-latency` 自动同步并按同一个电机 UDP 包计算时延分布 |
| 同时使用两项 | 上述组件；跨端测时还需 gPTP 锁到预期 GM | 同时观察门表、原包标识、PIN 时间和主机提交时刻 |

**55% 的电机窗口和 50 µs 的提前关闭是下面的命令示例。** 在 1 ms 周期内，它们合计让背景门关闭 600 µs，背景门开放 400 µs。电机类全周期可发，提前关闭给已经上线路的背景帧留出时间。100 Mb/s 下，1538 字节的线速占用约 123 µs；50 µs 有可能留下一段跨窗占用。软件 TAPRIO、网卡缓存和主机调度都会影响实际到达时间。选择参数时一起看电机 P95、最大值、PIN 实际落窗数以及背景流的吞吐和丢包。电机批次相位随着应用发送节奏变化，示例相位没有自动追踪功能。

### 2. 源码构建与诊断（开发人员）

#### 构建 V2 固件

以下示例假设三个源码仓库位于 `$HOME/ENCOS_project`，HPM SDK 版本为 1.12.1。V2 网关使用 `gateway-6e8y-v2` 预设。新建构建目录可避免旧 CMake 缓存覆盖正式的 OTA 编号。

```bash
cd "$HOME/ENCOS_project/Ethercat_8CAN"
export HPM_SDK_BASE="$HOME/hpm_sdk-1.12.1"
export GNURISCV_TOOLCHAIN_PATH="$HOME/.local/opt/hpm/gcc-13.2.0/rv32imac_zicsr_zifencei_multilib_b_ext-linux"
cmake --preset gateway-6e8y-v2 -B build/release-1.1.1
cmake --build build/release-1.1.1 --parallel 8
```

网关空闲时可经 USB OTA 升级。先确认串口对应网关，升级会中断当前通信。升级后的 `OTA STATUS` 应报告 `VERSION=13`，`VERSION GET` 应报告应用版本 `1.1.1`。应用版本可以区分曾在台架使用过相同 OTA 编号的实验包。

```bash
python3 tools/ota/update.py --port /dev/ttyACM0 --status
python3 tools/ota/update.py --port /dev/ttyACM0 --package build/release-1.1.1/ota/usb_device_update.upd
python3 tools/ota/update.py --port /dev/ttyACM0 --status
```

#### 构建带 TSN 参数的 emcli

公司仓库中 `apps/emcli` 是终端命令层，`packages/emcli-native` 是压力测试等命令的原生执行引擎。常规源码构建使用仓库声明的 pnpm 12.15.0、锁定依赖和匹配的 Encos Driver 4.3.3。开发机需能读取项目的 npm 源。文中的 `/usr/lib/emcli/bin/node` 使用台架发行版自带的 Node 24.22.1。若从零安装依赖，使用项目自己的锁文件：

```bash
cd "$HOME/ENCOS_project"/motor_cli
pnpm install --frozen-lockfile
pnpm -r build
/usr/lib/emcli/bin/node apps/emcli/dist/main.js stress --help
```

原生性能模块使用现有 4.3.3 核心 SDK 和匹配的 Node 头文件。按 `packages/emcli-native/scripts/build-perf.mjs` 设置 `EMCLI_DRIVER_PREFIX` 和 `NODE_INCLUDE_DIR`，执行 `pnpm build:perf`。Linux 安装包再装入下节构建的新版 Ethernet 插件和服务。

新版的 `stress`、`bench`、`control`、`play` 四个命令支持下列选项，所有显式目标须为 Ethernet。

| 命令选项 | 写入的配置 |
|---|---|
| `--tsn on\|off` | `enabled`，要求或关闭主机门控 |
| `--tsn-period-us 1000`、`--tsn-window-percent 55` | 周期和名义电机窗口占比，百分数支持两位小数 |
| `--tsn-guard-us 50`、`--tsn-phase-us 250` | 背景门提前关闭量和相位；`--tsn-phase-us auto` 复用当前共享门表的相位，首次创建时为 0 µs |
| `--pin-rx on\|off`、`--pin-sample-every 100` | 申请或关闭板端 PIN 采样，设置每 N 个合格下行数据报采一次 |

运行 `emcli stress --help` 可检查选项。显式开启门控时，新 CLI 在实际使用的插件目录检查自动门控能力，能在网关初始化前指出误选的旧插件。只请求 PIN 使用采样能力检查。省略所有扩展参数可继续使用原插件。源码开发时可以继续用 `--plugin-path` 指定配套插件。

#### 从工作区复刻 Ubuntu 安装包（发布人员）

先按上节构建 CLI 和原生模块。下面的命令将插件安装到工作区内的暂存目录，再把本次插件、后台程序、systemd 单元和授权策略一起打包。台架用户直接安装生成的 DEB 即可。

```bash
cd "$HOME/ENCOS_project"/motor_driver
cmake -S . -B build/tsn-delivery -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DENCOS_PLUGINS_LIST=ethernet -DENCOS_BUILD_TESTS=OFF -DENCOS_ENABLE_RELAY=OFF \
  -DENCOS_ENABLE_INSTALL=ON -DCMAKE_INSTALL_PREFIX=/usr -DCMAKE_INSTALL_LIBDIR=lib \
  -DENCOS_PLUGIN_INSTALL_LIBDIR=lib/encosPlugins '-DCMAKE_INSTALL_RPATH=$ORIGIN/deps:$ORIGIN/..'
cmake --build build/tsn-delivery --parallel 6
DESTDIR="$PWD/build/tsn-delivery/stage" cmake --install build/tsn-delivery
export EMCLI_TSN_DRIVER_PREFIX="$PWD/build/tsn-delivery/stage/usr"
cd ../motor_cli
/usr/lib/emcli/bin/node scripts/build-single.mjs
python3 scripts/ci/package.py --local-deb
```

此命令生成与构建机系统库匹配的本地 DEB。候选包生成于 `motor_cli/dist/artifacts/local-linux-amd64/2.1.8/`。发行流水线可使用已经包含相同资产的目标平台 Driver 包。裸 SEA 可运行 CLI，Linux 主机门控服务和授权策略随系统包安装。

#### 单独核对 PIN 上报

```bash
emcli stress Ethernet:enp3s0 --loop-period-ms 1 --pin-rx on --pin-sample-every 100
```

查看 `TSN_PIN_RX` 的 `session`、`sequence`、`port`、`valid`、`clock`、`gm` 和 `rx_ns`。采样单位为一个电机 UDP 包。`clock=LOCAL` 可用于检查板端接收时间是否递增。跨主机单向时延需要同一 GM。

#### 测量 PC 提交到 PIN 的单向时延

安装本版系统包后，普通用户在一个终端执行。例如在 1 kHz 的八路模拟电机压测中只增加测时：

```bash
emcli stress Ethernet:enp3s0 --loop-period-ms 1 --measure-pin-latency
```

测相同业务在 55% 电机窗口下的表现可用：

```bash
emcli stress Ethernet:enp3s0 --loop-period-ms 1 --measure-pin-latency --tsn on --tsn-period-us 1000 --tsn-window-percent 55 --tsn-guard-us 50 --tsn-phase-us 250
```

把接口名换成连接网关的物理网口。此功能面向单接口、单网关，默认每 100 个合格的电机 UDP 包采一次，可用 `--pin-sample-every` 设置间隔。测时选项自动打开 PIN 采样，与显式 `--pin-rx off` 冲突。带背景流量比较不同窗口时，保持外部流量、发送节拍和采样间隔一致。测量命令统计运行期间真实的流量工况，人工背景流由实验方按需施加。

换电脑时，安装包通过包管理器引入 linuxptp、ethtool 等依赖，安装本机服务、授权策略和 802.1AS 配置。专用网口需要提供可用的 PHC 和二层 gPTP 硬件时间戳，网关固件需要支持 PIN 报告和 GM 时间映射。网卡驱动由该电脑的系统提供。例如本台 RTL8125B 上经验证的 r8125 PTP 驱动可用，先前 r8169 仅报告软件时间戳。单 TX 队列也可单独启用主机门控。正常测时无需串口、工作区、台架脚本或另开的 ptp4l 终端。

**驱动预检与恢复（emcli 2.1.8 同版本更新）。** 已装旧构建的机器可在新 DEB 所在目录执行 `sudo apt install --reinstall ./emcli_2.1.8_linux_amd64.deb`。普通用户在交互终端运行原命令：

```bash
emcli stress Ethernet:enp3s0 --measure-pin-latency
```

1. CLI 先查询指定网口的硬件 TX、RX、原始时钟和 PHC 索引。满足条件的网卡直接进入原测时流程，也适用于其他厂商的驱动。
2. 首个已验证的备用驱动组合是 RTL8125B（PCI `10ec:8125`，修订 `05`）、当前驱动 `r8169`、本机内核已安装或已加载 `r8125 9.018.00-NAPI-DASH-PTP`。CLI 显示接口和 PCI 地址，说明断网影响，再提示 `[y/N]`。回车或输入 `n` 取消。无人值守的非交互会话遇到需切换的网卡会返回错误。当前驱动已提供 PHC 的非交互会话可以正常测量。
3. 确认后由 `pkexec` 通过本机 Polkit 认证代理申请管理员授权，专用程序重新核对 PCI 硬件与驱动版本，仅解绑该设备。程序等待同一设备重新出现，尝试重新激活先前的 NetworkManager 连接，再检查硬件时间戳。系统须允许加载该内核的模块（包括 Secure Boot 签名要求）。程序使用本机已有模块，不下载驱动。
4. 同步、发现、测量、采样或收尾失败，或者 CLI 在完成前断开，切换程序尝试重新绑定 `r8169` 并恢复之前的连接。查看 `Restored r8169` 或具体的恢复错误。取得有效样本后按 Ctrl+C 正常输出时延摘要，成功后本次开机继续使用 `r8125`。该操作不写启动配置。可用 `ethtool -i enp3s0` 和 `ethtool -T enp3s0` 核对实际驱动及 PHC。

台架验证（2026-12-01，Ubuntu 6.8.0-151-generic，RTL8125B）。网口已绑定 r8125 时直接取得 1120/1120 个有效配对。起始绑定 r8169 时输入 `n`，程序在授权前退出，仍绑定 r8169。输入 `y` 并授权后能在同一命令内完成切换和实板测时，两次测试分别取得 2134/2134 和 703/703 个有效配对。故意给 stress 一个无效压测目标以触发切换后的失败，日志出现 `Restored r8169`，台架通过 PCI 设备的 `driver` 链接复核了恢复结果。

服务按接口找到真实 PHC，在专用链路上启动 gPTP，或复用通过标准管理套接字 `/run/ptp4l` 访问且通过核对的已有实例。RTL8125B 的临时兼容设置按设备和驱动识别，测量结束时恢复。网关报告携带其锁定的 GM 身份。只有报告来自预期 GM、PIN=1、时间有效且和原下行会话与序号配对成功，才进入跨端换算。程序取 PC 提交前后读数的中点，用两侧单调时钟与 PHC 读数组合换算到 GM 时域，再从同一个包的 PIN 硬件接收时间中减去该值。该结果包含主机提交之后的排队、发送和 Ethernet 链路时间。测时模式下，开门控和关门控两种工况都通过内核 UDP 发送，使两组使用相同的 PC 提交位置。普通压测可以使用 AF_XDP 快速发送，其起点和排队路径与这项指标有差别。

结束时按 Ctrl+C，文本输出中的 `PC_SUBMIT_TO_PIN_EST` 给出以 ns 计的结果。加 `--json` 时，最终结果见 `data.pinLatency`。检查有效配对数、拒绝数、时延分位数和校准跨度。`Overview` 中的反馈丢失率仍单独统计。PC 校准跨度表示一次 PHC 读取的时间区间，能够帮助判断跨机测量的精度。更改板端固件、网口或门表后，应在该硬件组合上重新实测。

#### 门表怎样跟随命令变化

`--loop-period-ms` 设置应用的发送节拍，`--tsn-period-us` 设置内核门表周期。以文首两条命令为例，周期均为 1000 µs，相位均为 250 µs。55% 时，背景门每周期在 200–800 µs 关闭；40% 时，在 200–650 µs 关闭。电机和二层 gPTP 在这两段时间内独享主机发送调度，其余时段也可发送。提前关闭的 50 µs 独立于名义窗口。软件门表无法撤回已经开始上线的帧。

新命令先发现网关，Ethernet 插件通过本机 `/run/encos-tsn/control.sock` 提交网口、目标网关、UDP 端口、周期、占比、提前量和相位。后台服务以专用权限操作该网口，在多队列模式下将电机 UDP 与二层 gPTP 分到队列 1，其他帧分到队列 0。服务安装规则、回读正在执行的门表，插件核对回读值后开始门控发送。配置绑定在客户端持有的连接上。重启电脑后 socket 由 systemd 恢复，下次命令再按参数建立门表。

同一条 `--tsn on` 命令根据已启用的 TX 队列选择路径，启动日志 `TSN_GATE verified` 同时显示 `mode`。多队列网口使用 `mode=multi-tx`，要求默认 mq 根队列。只有 tx-0 时使用 `mode=single-tx-software`，服务保留原物理根队列。两者都要求链路已建立，且网口没有冲突的流量策略。内核或管理员策略不允许安装与核对门表时，显式启用会返回错误。

单队列模式在物理网口 egress 分类。电机 UDP 和二层 gPTP 直接发送，其他经过该分类器的流量暂时转入服务创建的双队列 veth（`encbg<网口索引>`）上的软件 TAPRIO。背景门打开后，帧经另一个虚拟端口回到同一物理网口，回送规则避免重复排队。最后一个客户端正常退出时，服务删除自己的过滤器及虚拟端口。窗口、相位、保护间隔和固件协议沿用原配置。两个虚拟设备名供服务使用，系统需提供 veth、mirred、flower、skbedit 和 TAPRIO。

窗口控制背景包进入物理发送路径的时间。已经进入物理队列的积压和正在上线的帧仍会占用链路。绕过内核 egress 的发送方式（如 AF_XDP 直接 TX）也绕过软件门控。背景流量的排队和抓包可能在多个设备上可见，性能验收宜在对端观测实际到达量。仅开启门控无需 PHC；如另加 `--measure-pin-latency`，仍需同一网口提供可用的 PHC 及硬件时间戳。

安装包的 Polkit 策略授权当前活动的本地用户及 root。SSH 或系统账户部署可以由管理员为指定用户或组授权 `cn.encos.emcli.manage-tsn`。排查安装时可查看 `systemctl status encos-tsn.socket` 和 `journalctl -u encos-tsn.service`。已有第三方门表或 egress 规则时，工具会报告冲突，原所有者可先处理该网口。

#### 配置从哪里进来

四个原命令共用 [ethernetTsn](../../motor_cli/apps/emcli/src/ethernet-tsn.ts)，发现、扫描和正式运行传入相同的配置。门表参数经本机控制套接字送达 Linux，板端需要的订阅选项继续使用现有 EMM1 报文。

SDK 沿用现有 `MakeAdapterV2` / `extend` 创建入口，放在顶层 `{"tsn":{...}}`。对于原版 emcli 2.1.4 或 2.1.7，本地新 Ethernet 插件也接受本进程环境变量 `ENCOS_ETHERNET_TSN`，值是内层对象。显式 `extend.tsn` 优先；同一进程创建的其他类型适配器不读取它。按 CAN 总线设置 `buses.*.tsn` 会报错，物理网口共享一张门表。调整配置通过重新创建适配器生效。

使用已有 Node SDK 的调用方可以直接传入配置，例如只订阅 PIN 时间戳：

```javascript
const adapter = runtime.createAdapter({
  type: "Ethernet",
  interfaceName: "enp3s0",
  extend: { tsn: { pin_rx: true, sample_every: 100 } }
})
```

| JSON 字段 | 含义 |
|---|---|
| `enabled` | 布尔，默认 false。仅 Linux 可启用，由插件请求服务建立该网口、全部网关地址和数据端口对应的门表，成功回读后启用 |
| `period_us` | 整数 1–1,000,000，启用门控时默认 1000 |
| `motor_window_bp` | 1–9999，单位为万分之一周期；5500 表示 55%，默认 5500 |
| `guard_us` | 提前关闭背景类的微秒数，默认 50。提前量与电机窗口之和必须小于一个周期 |
| `phase_us` | 从周期起点到名义电机窗口起点，0 到 period_us−1。可省略；新建时取 0，共用时取现有相位 |
| `pin_rx`、`sample_every` | 前者默认 false。打开后每 N 个合格非空 EMR2 电机数据报选第 N 个，N 默认为 100，范围 1 到 4294967295 |

#### Linux 门控服务

安装包中的 `/usr/lib/emcli/tsn/encos-tsn-gate` 由 C++17 编译。启用门控时，[插件客户端](../plugins/adapter/utils/ethernetBase/transport/linux/tsn_gate.cc) 通过现有 Unix 套接字提交请求。[后台服务](../plugins/adapter/ethernet/transport/linux/tsn_gate_service.cc) 核对本机调用者的权限，并跟踪持有门表的连接。[内核门表操作](../plugins/adapter/utils/ethernetBase/transport/linux/tsn_gate_kernel.cc) 将参数换算成各段时长，通过 `tc` 安装、回读和清理。电机数据仍由插件和内核发送。

升级前结束当前门控命令，待门表释放后再安装新版。安装后可运行 `file /usr/lib/emcli/tsn/encos-tsn-gate` 核对本机 ELF。新增 Python 代码位于原有的打包程序及两项发布回归中，只在开发和发布时运行。

### 3. 从命令追踪到源码

代码路径从工作区根 `/home/ayh/ENCOS_project` 算起。下面的相对链接从本文打开。

| 位置 | 函数与变化 |
|---|---|
| [emcli 参数解析](../../motor_cli/apps/emcli/src/ethernet-tsn.ts)、[stress 命令](../../motor_cli/apps/emcli/src/commands/stress.ts)、[原生执行引擎](../../motor_cli/packages/emcli-native/native/engine/perf.cc) | CLI 校验开关、百分比精度、适配器类型和窗口边界。55% 转为 5500 个基点。命令沿用原有 timing/extend 参数把 tsn 对象交给 Ethernet 工厂，后续每个电机包继续走原数据接口 |
| [stress 生命周期](../../motor_cli/apps/emcli/src/commands/stress.ts)、[时钟客户端](../../motor_cli/apps/emcli/src/pin-clock.ts) | `--measure-pin-latency` 在常规发现和压测前取得同步服务连接，自动在本次会话申请 PIN 采样。Ctrl+C 结束采样并排空原有反馈，随后释放时钟服务连接，输出本轮摘要。 |
| [时延统计](../../motor_cli/apps/emcli/src/pin-latency.ts)、[Ethernet 插件](../plugins/adapter/utils/ethernetBase/ethernet_base_adapter.cc) | 插件将 固件上报的 PIN 事件和对应 PC 提交前后时间通过进程私有套接字送到 CLI。统计模块核对 GM、时钟域和会话，用整数纳秒在相邻 PHC 校准点间插值。MIN/MAX、计数覆盖整轮。中位数、P95 精确统计最近至多 65,536 个有效样本，JSON 的 `quantileSamples` 给出实际样本数。 |
| [Linux 时钟服务](../plugins/adapter/utils/ethernetBase/transport/linux/tsn_clock.cc)、[gPTP 配置](../plugins/adapter/ethernet/transport/linux/gPTP.cfg) | 从接口的 ethtool 能力找到 PHC，启动或核对 `ptp4l`，经 `pmc` 检查 MASTER、链路能力和主时钟身份。使用真实的板端 PIN 报告确认对端 GM，在结束或连接关闭时释放本轮持有的同步设置。 |
| [系统包构建](../../motor_cli/scripts/ci/package.py)、[单文件构建](../../motor_cli/scripts/build-single.mjs)、[socket](../plugins/adapter/ethernet/transport/linux/encos-tsn.socket)、[service](../plugins/adapter/ethernet/transport/linux/encos-tsn.service)、[Polkit 策略](../plugins/adapter/ethernet/transport/linux/cn.encos.emcli.manage-tsn.policy) | 发布端配套打包 Ethernet 插件和服务。安装脚本处理 socket；服务按请求启动，并对变更请求核验本地用户权限。终端用户无需自行运行 root 工具 |
| [插件工厂](../plugins/adapter/ethernet/plugin_entry.cc)、[配置解析](../plugins/adapter/utils/ethernetBase/tsn_config.h) | 现有工厂把 extend 交给 Ethernet 适配器。`ReadTsnConfig` 解析两种配置入口并校验窗口、单位和作用范围 |
| [CAN 位时序](../plugins/adapter/utils/ethernetBase/ethernet_timing.h)、[适配器复用](../plugins/adapter/utils/ethernetBase/ethernet_base_adapter.cc) | `tsn` 作用于整个以太网口。初始化每路 CAN 时，`BuildGatewayChannelTimings` 沿用各通道的波特率和采样点。`stress` 扫描后逐个获取电机时可以重复传入相同的 TSN 设置。改变已启用的采样间隔或门控参数需要重建适配器。 |
| [适配器构造和收发线程](../plugins/adapter/utils/ethernetBase/ethernet_base_adapter.cc) | 发现从站，向本机服务申请并回读门表，逐站建立管理会话，然后配置已有数据通道。PIN 采样使用单独的 info 记录器，按原下行包键打印结果。门表服务连接关闭会使已启用门控的发送线程退出 |
| [服务入口](../plugins/adapter/ethernet/transport/linux/tsn_gate_service.cc)、[门表操作](../plugins/adapter/utils/ethernetBase/transport/linux/tsn_gate_kernel.cc)、[客户端](../plugins/adapter/utils/ethernetBase/transport/linux/tsn_gate.cc) | `ConfigureTsnGate` 建立连接，`RequestTsnGate` 发送配置并核对返回值。后台管理接口的租约，写入并核对实际起作用的 TAPRIO 门表和过滤器。最后一个持有者退出时，服务清理它拥有的配置 |
| [管理会话](../plugins/adapter/utils/ethernetBase/ethernet_management.cc)、[管理报文编解码](../plugins/adapter/utils/ethernetBase/protocol/management_protocol.cc) | `ProbeRelayCapabilities` 按请求号与网关 UUID 读取能力。`SubscribeTsn` 用已有订阅命令申请并校验 ACK。`PinApplied` 检查已获准的租约，再交付报告 |
| [Linux 数据通道](../plugins/adapter/ethernet/transport/linux/xdp.cc)、[Windows 数据通道](../plugins/adapter/utils/ethernetBase/transport/udp_transport.cc)、[PIN 报告解码](../plugins/adapter/utils/ethernetBase/protocol/gateway_payload.cc) | 门控开启时 Linux 用普通 UDP 发送，让 skb 经过 qdisc。接收仍沿用现有通道。Windows 支持报告解码与提交记录。发送侧按从站、下行 session 和 sequence 保存最近 512 个槽位。报告与 CAN 记录分别交付；键错误、重复或被覆盖时不会给出伪配对 |
| [网关管理分发](../../Ethercat_8CAN/src/management/gateway_management.c)、[EMM1 布局](../../Ethercat_8CAN/src/protocol/gateway_wire.h)、[订阅状态](../../Ethercat_8CAN/src/protocol/gateway_pin_subscription.h) | 能力位按构建和运行模式发布。管理源 IP、端口及网关 UUID 确定订阅，按数据端点和会话发送；已有所有者时另一个端点无法抢占 |
| [网关 UDP 收发](../../Ethercat_8CAN/src/app/udp_main.c)、[PIN 硬件戳](../../Ethercat_8CAN/src/platform/network/udp_tsw.c)、[gPTP 映射](../../Ethercat_8CAN/src/platform/network/udp_gptp.c) | `sample_pin` 在检查通道和记录之后、CAN 队列容量判定之前，取本个接收 pbuf 的 PIN 硬件戳。`udp_gptp_identified_time` 尝试映射到当前 GM。`send_pin_report` 校验租约代次、数据端口与会话后发出独立报告。PIN 报告证明已抵达网关，CAN 是否成功发送需要单独的事件 |
| [固件事件编号与编码](../../Ethercat_8CAN/src/protocol/emr2.h)、[76 字节编码器](../../Ethercat_8CAN/src/protocol/emr2.c)、[插件事件定义](../plugins/adapter/utils/ethernetBase/protocol/gateway_payload.h) | 两端使用相同事件编号。通用 EMR2 解码维持保留字段和 TLV 长度校验 |

#### EMM1 控制路径：UDP 5001

发现和初始 CAN 配置沿用现有流程。PC 先用既有身份和能力探测，再对支持 v1 的从站发送扩展订阅。各偏移以下标 0 起算，多字节整数采用小端。

| 报文 | 位置 | 含义 |
|---|---|---|
| `GW_CAPABILITIES_GET=14 → GW_CAPABILITIES=15` | 28–31、32–35、36–39 | 依次是 EMR 版本位图、最大 UDP 载荷、features。features bit0 表示扩展订阅及 PIN 采样，bit1 表示支持映射 GM 时间。实际锁定状态看每份报告 |
| `GW_SUBSCRIBE=3`，共 64 字节 | 8–11、12–27 | 原有请求号、16 字节网关 UUID；普通订阅仍可按原格式执行 |
| 同上 | 28、29 | 扩展版本 1；标志 bit0 为主机已请求门控，bit1 为申请 PIN 采样 |
| 同上 | 30–31、32–35、36–39 | 电机窗口万分比 u16、周期 µs u32、提前关闭时间 µs u32 |
| 同上 | 40–43、44–47、48–63 | 每 N 包采样 u32；相位 µs u32，未指定编码为 0xffffffff；末 16 字节置零 |
| `GW_SUBSCRIBED=4` | 52–55、56、57、58–59、60–63 | 原状态、扩展版本、已应用标志（bit1 为采样获准）、两个保留零字节、实际 N。主机门控的生效证据来自本机服务和 tc |
| `GW_UNSUBSCRIBE=6` | 原格式 | 按原端点撤销；当前采样所有者的订阅随之解除。管理续订每 3 s，采样租约 10 s，相同配置的续订保留采样计数 |

#### EMR2 数据路径：UDP 5000

原有电机下行包、最多 512 字节时的批次打包示例（64 个 8 字节 PVT 记录分成 24+24+16）以及 CAN 上行反馈继续使用原协议。采样另外发送一个上行 type=2 的 EMR2 数据报，长度和头长都是 76，CAN 记录数为 0。上行包的 sequence 属于网关，配对使用第二个 TLV 中的**原下行**键。

| 字节 | 字段 |
|---|---|
| 0–31 | 普通 EMR2 头，类型 2；保留标志与 24–31 填零 |
| 32–35 | 可选 TLV type=1，value 长 24 |
| 36–43 | 版本 1、事件编号、时钟域（0 板端，1 GM）、标志（bit0 有效、bit1 已同步）、端口（PIN=1）、三个零字节 |
| 44–51、52–59 | 硬件事件时间 u64 ns；8 字节 GM 身份，按身份字节顺序传输。本地时间域 GM 身份为零 |
| 60–63 | 可选 TLV type=2，value 长 12 |
| 64–67、68–71、72–73、74–75 | 原下行 session u32、原下行 sequence u32、原记录索引 u16、两个零字节。PIN 是整包事件，索引 0xffff |

**以后增加三个反馈点**时，沿用这个独立报告，分别分配事件 2、3、4。目前只产生事件 1。编号已写入两端源码，未来还须增加采集、能力协商和解码，遇到新事件的本版客户端可继续读原有业务数据。

| 编号 | 事件 | 后续实现时须明确 |
|---|---|---|
| 1 | PIN 收到下行 UDP | 本版使用原下行 session/sequence，单包内的所有 CAN 记录共享这一次 Ethernet 到达 |
| 2 | CAN 发送成功 | 用控制器实际成功完成事件及原记录索引。若需区分 SOF、EOF，应给出硬件时间戳实际采样边沿 |
| 3 | CAN 收到电机反馈 | 保存接收时间、总线及记录身份；连续同 ID 命令必须有足够的关联依据。关联不唯一时应显式报告 |
| 4 | POUT 发出反馈成功 | 从实际 POUT 发送完成事件取时间，再另行报告。避免对时间戳报告本身采样形成回环 |

### 4. 验收与兼容性

1. 关闭两项扩展，以原 emcli 命令记录八路发现、反馈、丢包率和帧率。旧板和其他型号可继续采用原有协商路径。新板只有在被支持的客户端显式订阅后才发送独立报告。只申请主机门控可与旧板配合；明确要求 PIN 采样而无能力、未获 ACK 或强制 EMR1 时会报错。
2. 单独打开采样，核对同一从站的原 session、sequence 与报告是否对应。固件只留一个待发样本，优先让 CAN 业务反馈发送；硬件戳缺失或拥塞都可能少报，报告数不能用来推算电机丢包率。
3. 用实机同时验证门控和背景流。分别记录无背景、相同背景下无保护、有保护三种工况的延迟分布、落窗数、背景吞吐及丢包率。读取 `tc -s qdisc show dev enp3s0` 和 `tc -s filter show dev enp3s0 egress` 的两次计数差。进入保护类的规则是指定网关 IPv4/UDP 目标端口，以及二层 gPTP (0x88f7)；同网关同端口的其他数据也会被归入保护类。此版针对未标 VLAN 的直接连接。
4. 若要计算 PC 提交到 PIN 的一程延迟，先看 `valid=1`、`paired=1`、`clock=GM`、GM 身份与 PC 相符，再把 PC 的单调时钟换算到同一 GM/PHC 时域。`submit_mono_before_ns/after_ns` 是 PC 提交调用的前后界。`rx_ns` 与单调时钟起点不同，不能直接相减。沿用台架的夹逼校准，报告换算跨度、接受/拒绝数和分位数；RTL8125B 普通 UDP 当前以软件提交为起点。板端日志 `TSW GPTP` 应显示 `AS=1 SLAVE=1 SYNC=1` 并核对 GM。系统包测量服务用网卡与驱动指纹限定兼容处理。
5. 最后一个持有门表的 emcli 退出后复跑原命令，核对路由、门表清理和反馈。若门表进程被强杀，内核可能保留 qdisc。此时先确认配置所有者再恢复；工具会拒绝接管已被占用的门表。门控覆盖电脑的发送口，板端 CAN 仲裁、排队和 POUT 方向需要分别验证。

#### 本次发布整理的验证范围

HPM SDK 1.12.1 已成功交叉编译 V2/TSW 和 V1/ENET 固件。V2 安装清单为应用 1.1.1、OTA 13。固件的 23 项主机测试及 Linux 驱动的 79 项 Ethernet/EMR2 回归通过。emcli 通过 TypeScript 类型检查、15 项命令兼容与时序测试、18 项发布脚本测试。Ubuntu amd64 DEB 解包后验证了版本号、门控和测时帮助项、C++ 服务入口及 Fake 设备扫描。本次验证在构建机完成，以下时延数据来自此前的实板运行。

### 5. 代表性台架数据

以下为版本整理前留存的 V20 实板数据。主机经 RTL8125B、100 Mb/s 专线连接 HPM6E8Y V2，八路 CAN 共 64 台模拟电机，节拍 1 ms，背景流量目标 20 Mb/s。开门控时提前关闭 50 µs，相位为 250 µs。统计起点为主机提交普通 UDP，终点为同一包的 PIN 硬件接收时间，两者通过 gPTP 换算到相同 GM。表中时间单位为 µs。

| 网口发送队列 | 电机保护窗 | 有效配对数 | 中位数 | P95 | 最大值 |
|---|---:|---:|---:|---:|---:|
| 双队列 | 关 | 1182 | 59.617 | 159.703 | 214.188 |
| 双队列 | 55% | 1174 | 51.416 | 79.392 | 112.513 |
| 双队列 | 40% | 1179 | 53.365 | 129.183 | 236.160 |
| 单队列，第 1 轮 | 关 | 1354 | 70.108 | 179.317 | 236.299 |
| 单队列，第 2 轮 | 55% | 1355 | 59.389 | 116.331 | 261.627 |
| 单队列，第 3 轮 | 55% | 1353 | 69.485 | 130.364 | 218.969 |
| 单队列，第 4 轮 | 关 | 1354 | 67.590 | 177.996 | 235.814 |

双队列 55% 窗口的 P95 较关门控下降约 50%。单队列按关、开、开、关复测，两次开启的 P95 均低于两次关闭，但其中一次最大值达到 261.627 µs。这个窗口改善了该工况的尾部时延，最大值仍受调度和排队影响。有效配对数用于计算时延；这七组摘要没有给出逐帧落窗数。电机反馈缺失另由 stress 的 `Overview` 统计。

原始记录可按目录和组号核对。双队列取自 `tsn2-pin-compare-db_fc6eh` 下的 `off`、`55-synced-gye9qcbm`、`40-synced-ge6a68mv` 的 `measurement.log`。单队列取自 `emcli-pin-20m-af04bh64` 下四个编号目录的 `stress.log`。同组 `physical-tx.log` 在主机物理网口分别捕获 56,795、56,853、56,872、56,868 个出站背景帧，四次抓包的内核丢弃计数均为零。
