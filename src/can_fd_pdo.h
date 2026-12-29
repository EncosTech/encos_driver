// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

#pragma once

#include "example_soem/ethercat_layer.h"

enum {
    EC_CAN_SLOT_SIZE = 14,
    EC_CAN_SLOT_PAYLOAD_SIZE = 8,
};

bool ec_is_can_fd_layout(const EcSlavePdoLayout* layout);
bool ec_can_fd_frame_is_valid(const EcCanFrame* frame);
size_t ec_can_slots_for_length(size_t len);
void ec_can_fd_write_frame(uint8_t* first_slot, const EcCanFrame* frame);
bool ec_can_fd_slot_reserved(const EcMaster* master, uint16_t slave, uint16_t bus, size_t slot);
/** @brief 写入连续 PDO。完成或尾片过期时出队，返回 false 表示仍需保留在队首。 */
bool ec_can_fd_insert_frame(uint8_t* bus_output, size_t slots, size_t* next, EcCanTxEntry* entry,
                            uint64_t now_ns, uint32_t period_us);
bool ec_can_fd_read_slot(const uint8_t* slot, bool legacy_short_slots, EcCanFrame* frame);
void ec_can_fd_begin_input(EcCanFdGroup groups[EC_CAN_FD_GROUPS_PER_BUS], uint64_t now_ns);
bool ec_can_fd_receive_slot(const uint8_t* slot, bool legacy_short_slots,
                            EcCanFdGroup groups[EC_CAN_FD_GROUPS_PER_BUS], uint64_t deadline_ns,
                            EcCanFrame* frame);
