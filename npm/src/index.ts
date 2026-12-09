// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

export {
  FakeCommandKind,
  FakeReplyMode,
  FakeWritePolicy,
  LogLevel,
  MotorModel,
  MotorParameter,
} from './constants.js'
export { createEncosRuntime } from './create-runtime.js'
export type {
  BusKey,
  BatteryPassiveCommands,
  BatteryStatusResult,
  ControlResult,
  CreateAdapterOptions,
  CreateFakeAdapterOptions,
  CurrentControlCommand,
  FakeCommandRecord,
  FakeFeedbackInput,
  FakeRawMessageRecord,
  ImuStatusResult,
  PosControlCommand,
  PVTControlCommand,
  RuntimeOptions,
  SpdControlCommand,
  StatusResult,
  WebSerialBridge,
  WebSerialOpenOptions,
  WebSerialPort,
  WebSerialRequestOptions,
  WebSerialStatus,
} from './types.js'

export type {
  AdapterStatistics,
  BusStatistics,
  CanBusStatistics,
  PinSample,
  CanErrorCounters
} from './adapter.js'

export { StatisticsStatus, ErrorCounterKind } from './adapter.js'
