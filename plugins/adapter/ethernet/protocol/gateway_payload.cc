// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

#include "gateway_payload.h"

#include <algorithm>
#include <stdexcept>

#include "utils/emr2/relay_frame.h"
namespace encos::ethernet {
namespace {
bool Valid(const MotorMessage& message) {
    const auto& m = message.data;
    return message.bus_idx >= 0 && message.bus_idx < 8 && m.len <= 64 && !(m.frame_flags & 0xf0) &&
           m.id <= ((m.frame_flags & 1) ? 0x1fffffffU : 0x7ffU) &&
           (!(m.frame_flags & 4) || (m.frame_flags & 2)) &&
           !((m.frame_flags & 8) && (m.frame_flags & 2));
}
// 返回 false 表示已识别的 V1 PIN 报告格式错误。未来的事件仍作为零记录消息忽略。
bool ReadPinReport(const RelayEnvelope& frame, std::optional<PinReport>* report) {
    const std::vector<uint8_t>* stamp = nullptr;
    const std::vector<uint8_t>* key = nullptr;
    unsigned stamps = 0, keys = 0;
    for (const auto& ext : frame.extensions) {
        if (ext.type == 1) {
            ++stamps;
            if (ext.value[0] == 1 && ext.value[1] == static_cast<uint8_t>(TimestampEvent::PinRx))
                stamp = &ext.value;
        } else if (ext.type == 2) {
            ++keys;
            key = &ext.value;
        }
    }
    if (!stamp)
        return true;
    if (stamps != 1 || keys != 1 || (*key)[8] != 0xff || (*key)[9] != 0xff || (*key)[10] ||
        (*key)[11])
        return false;
    PinReport result;
    result.synchronized = (*stamp)[2] == 1;
    result.valid = ((*stamp)[3] & 1) != 0;
    if ((*stamp)[2] > 1 || (*stamp)[3] != (result.synchronized ? 3 : (result.valid ? 1 : 0)) ||
        (*stamp)[4] != 1 || (*stamp)[5] || (*stamp)[6] || (*stamp)[7])
        return false;
    result.port = (*stamp)[4];
    std::copy_n(stamp->begin() + 16, 8, result.gm_id.begin());
    if (result.synchronized == std::all_of(result.gm_id.begin(), result.gm_id.end(), [](auto v) {
            return v == 0;
        }))
        return false;
    for (unsigned i = 0; i < 8; i++)
        result.timestamp_ns |= uint64_t((*stamp)[8 + i]) << (8 * i);
    if (!result.valid && result.timestamp_ns != 0)
        return false;
    for (unsigned i = 0; i < 4; i++) {
        result.session |= uint32_t((*key)[i]) << (8 * i);
        result.sequence |= uint32_t((*key)[4 + i]) << (8 * i);
    }
    if (report)
        *report = result;
    return true;
}
}  // namespace
std::vector<uint8_t> EncodePayload(const MotorMessages& messages) {
    if (messages.size() > kMaxPayloadMessages ||
        std::any_of(messages.begin(), messages.end(),
                    [](const auto& m) {
                        return m.data.len > 8;
                    }) ||
        !std::all_of(messages.begin(), messages.end(), Valid))
        throw std::invalid_argument(
            "EMR1 requires at most 80 valid CAN records, buses 0..7, data <=8 bytes");
    return EncodeRelayFrames(RelayFrameType::RelayToHelper, messages);
}
std::optional<MotorMessages> DecodePayload(const uint8_t* data, std::size_t size,
                                           std::optional<PinReport>* report,
                                           std::vector<ReceivedPinSample>* samples) {
    if (report)
        report->reset();
    if (!data || size < 8 || size > 1472)
        return std::nullopt;
    const auto frames = DecodeRelayPackets(std::vector<uint8_t>(data, data + size));
    if (!frames || frames->empty())
        return std::nullopt;
    const bool legacy = frames->front().protocol == RelayProtocol::Emr1;
    if ((!legacy && frames->size() != 1) || (legacy && size > 1448))
        return std::nullopt;
    MotorMessages messages;
    std::vector<ReceivedPinSample> packet_samples;
    for (const auto& frame : *frames) {
        if (frame.type != RelayFrameType::HelperToRelay ||
            (legacy && frame.protocol != RelayProtocol::Emr1) ||
            (legacy && messages.size() + frame.records.size() > kMaxPayloadMessages))
            return std::nullopt;
        if (!legacy && frame.records.empty() && !ReadPinReport(frame, report))
            return std::nullopt;
        for (const auto& record : frame.records) {
            if (!Valid(record.message))
                return std::nullopt;
            if (samples && !legacy) {
                if (auto reply = DecodePinSampleReply(frame.type, record))
                    packet_samples.push_back({messages.size(), frame.session_id, *reply});
            }
            messages.push_back(record.message);
        }
    }
    if (samples)
        *samples = std::move(packet_samples);
    return messages;
}
}  // namespace encos::ethernet
