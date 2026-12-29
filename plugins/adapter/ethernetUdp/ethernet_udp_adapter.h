// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

#pragma once
#include "utils/ethernetBase/ethernet_base_adapter.h"
namespace encos {
/** @brief 创建 EthernetUdp 插件适配器。 */
BaseAdapter* CreateEthernetUdpAdapterStatic(const std::string& interface_name,
                                            const std::string& logger_name, LogLevel level);

/**
 * @brief 创建 EthernetUdp 插件适配器并接收 extend 配置串
 * @param interface_name 网卡名或 `网卡@IPv4[,端口]` 连接串
 * @param logger_name 日志记录器名称
 * @param level 日志级别
 * @param extend_json 宿主规范化的扩展配置串；空串等同空信封
 * @return 适配器指针
 * @throws std::runtime_error 信封结构非法、位时序字段非法、指向不存在的总线，或网关初始化失败
 *
 * 识别字段与 Can 插件统一：`bitrate`、`sample_point`、`dbitrate`、`dsample_point`；
 * 采样点以 0-1 小数给出，写入网关报文前换算为千分比整数。总线标识为 `<slave>:<channel>`
 * 或其等价裸索引，可逐通道覆盖，例如
 * `{"bitrate": 1000000, "buses": {"2:5": {"bitrate": 500000}}}`
 */
BaseAdapter* CreateEthernetUdpAdapterStaticWithExtend(const std::string& interface_name,
                                                      const std::string& logger_name,
                                                      LogLevel level,
                                                      const std::string& extend_json);
}  // namespace encos
