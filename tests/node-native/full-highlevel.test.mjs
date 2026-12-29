// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

import assert from 'node:assert/strict'
import { test } from 'node:test'
import { resolve, join } from 'node:path'
import { pathToFileURL } from 'node:url'
import { mkdtempSync, existsSync, rmSync } from 'node:fs'
import { tmpdir } from 'node:os'
import { setTimeout as delay } from 'node:timers/promises'
const root = process.env.ENCOS_NODE_PACKAGE_ROOT
if (!root) throw new Error('ENCOS_NODE_PACKAGE_ROOT is required')
const api = await import(pathToFileURL(resolve(root, 'dist/index-native.js')).href)
const model = api.MotorModel.EC_A4310_P2
async function fixture(t) {
  const runtime = await api.createEncosRuntime()
  t.after(() => runtime.dispose())
  const adapter = runtime.createFakeAdapter()
  adapter.fake.seedMotor(0, 1, model)
  return { runtime, adapter, bus: adapter.getBus(0) }
}

test('complete model/parameter/enumeration exports and typed model helpers', async t => {
  const { runtime } = await fixture(t)
  assert.equal(Object.keys(api.MotorParameter).length, 21)
  assert.equal(api.MotorError.NoResponse, 255)
  assert.equal(api.MotorCommunicationMode.CanOpen, 2)
  assert.equal(api.MotorStopMode.RegenerativeBrake, 4)
  assert.equal(api.PmsCommand.EnableChannel6, 8192)
  assert.equal(api.GloveCalibrationStatus.Success, 160)
  assert.equal(api.GloveFinger.Pinky, 4)
  assert.equal(api.gloveCalibrationEncoderMask(9), 512)
  assert.throws(() => api.gloveCalibrationEncoderMask(10), /0\.\.9/)
  assert.equal(api.canFrameFlagsHaveValidCanFdBits(2), false)
  assert.equal(api.canFrameFlagsUseCanFd(6), true)
  assert.equal(api.sanitizeCanFrameFlags(255), 15)
  for (const [name, value] of Object.entries(api.MotorModel)) {
    assert.equal(runtime.motorModelToString(value), name)
    assert.equal(runtime.stringToMotorModel(name), value)
    assert.equal(typeof runtime.getMotorModelRanges(value).brake, 'boolean')
  }
  assert.equal(runtime.getMotorModelRanges(api.MotorModel.EC_A8116_H32_100_B).brake, true)
  assert.ok(runtime.getVersion())
  assert.ok(Array.isArray(runtime.getAvailableAdapterTypes()))
  assert.equal(runtime.getAvailableAdapterTypes().includes('Fake'), false)
  assert.ok(Array.isArray(runtime.getAvailableInterface('Fake')))
  assert.equal(runtime.manager.makeReceiveUniqueId(-1, 0xffffffff), 0xffffffffffffffffn)
  assert.equal(runtime.manager.makeReceiveUniqueId(0, 1), 1n)
})

test('adapter, bus and manager wrappers cover configuration, status, creation and index migration', async t => {
  const { runtime, adapter, bus } = await fixture(t)
  assert.equal(adapter.getInterfaceName(), adapter.interfaceName)
  assert.ok(adapter.getFakeAdapterControl())
  assert.equal(adapter.getBuses().get(0), bus)
  adapter.setMaxStatusLifeCycle(10)
  assert.equal(adapter.getMaxStatusLifeCycle(), 10)
  adapter.setStatusMedianFilterWindowSize(1)
  adapter.setStatusLimitFilterMaxDeltas({ position: NaN, speed: Infinity, current: -1, motorTemperature: -1, mosTemperature: -1 })
  const motor = await runtime.manager.createMotor(bus, 1, { model, canfd: false, frameFlags: 0 })
  assert.equal(bus.selectMotor(1), motor)
  assert.equal(runtime.manager.findMotor(bus, 99), undefined)
  assert.equal(bus.getMotors().get(1), motor)
  adapter.fake.injectFeedback(0, 1, { position: 0.5, speed: 1, current: 1 })
  assert.ok(adapter.getMotorStatus(0, 1, 0))
  assert.ok(Array.from(adapter.getMotorStatus().keys()).every(key => typeof key === 'bigint'))
  assert.equal(runtime.manager.migrateMotorIndex(motor, 2), true)
  assert.equal(motor.index, 2)
  assert.equal(bus.selectMotor(2), motor)
  assert.equal(bus.selectMotor(1), undefined)
  assert.equal(bus.getBusIndex(), 0)
  assert.equal(bus.hasExternalDevice(), false)
  assert.equal(bus.startAutoAssignCanId(3), true)
  assert.equal(bus.stopAutoAssignCanId(), true)
  assert.equal(bus.startImu(), true)
  assert.equal(bus.stopImu(), true)
  adapter.setSyncMode(true)
  bus.setSyncMode(true)
  await motor.spdControl({ speed: 0, current: 0 })
  bus.commit()
  adapter.commit()
  adapter.setSyncMode(false)
  bus.setSyncMode(false)
})

test('full Fake snapshot seeding, rich records, observers, message constructors and clearing', async t => {
  const { runtime, adapter, bus } = await fixture(t)
  const snapshot = adapter.fake.createSnapshot(model)
  Object.assign(snapshot, { fwVersion: 0x26010100, productId: 0xf1234567, hwVersion: 0x25010100, calFlag: 1, rawAngleDeg: 12, calAngleDeg: 13 })
  adapter.fake.seedMotor(0, 2, snapshot)
  adapter.fake.disableAutoCreateMotor()
  adapter.fake.enablePositionError(false)
  const motor = await bus.getMotor(2, { model })
  assert.equal((await motor.getParameter(api.MotorParameter.ProductId)), 0xf1234567)
  assert.equal(adapter.fake.getMotorSnapshot(0, 2).ranges.fwVersion, snapshot.ranges.fwVersion)
  assert.equal(adapter.fake.getMotorSnapshot(0, 2).productId, snapshot.productId)
  const records = []
  adapter.fake.setDecodedCommandObserver(record => records.push(record))
  adapter.fake.enableCommandRecording(false)
  const before = adapter.fake.getDecodedCommandRecords().length
  await motor.posControl({ position: 0.2, speed: 1, current: 1, feedbackType: 0, feedback: 2 })
  await delay(20)
  assert.equal(adapter.fake.getDecodedCommandRecords().length, before)
  assert.ok(records.some(record => record.kind === api.FakeCommandKind.PosControl && record.payload.feedbackType === 2))
  assert.equal(typeof records.at(-1).formattedText, 'string')
  adapter.fake.clearDecodedCommandObserver()
  adapter.fake.enableCommandRecording()
  await motor.curControl({ current: 0, feedbackType: 0 })
  assert.equal(adapter.fake.getLastDecodedCommand().kind, api.FakeCommandKind.CurControl)
  assert.ok(Array.isArray(adapter.fake.getReplyRecords()))
  assert.ok(Array.isArray(adapter.fake.getFormattedSentCommands()))
  assert.ok(Array.isArray(adapter.fake.getRawSentMessages()))
  const status = { error: 0, position: 1, speed: 2, current: 3, motorTemperature: 25, mosTemperature: 30 }
  const feedback = adapter.fake.makeFeedbackMessage(0, 2, status)
  adapter.fake.injectMessage(feedback)
  assert.ok(motor.getStatus(0).hasValue)
  assert.ok(adapter.fake.makeParameterReply(0, 2, api.MotorParameter.Position, [0, 0, 0, 0]).data.len > 0)
  assert.ok(adapter.fake.makeWriteAck(0, 2, api.MotorParameter.CanTimeout, [0, 0]).data.len > 0)
  assert.equal(runtime.manager.dispatchReceive(adapter, 0, feedback.data), true)
  assert.equal(runtime.manager.dispatchUnknownReceive(adapter, 0, { id: 99, frameFlags: 0, len: 1, data: [0] }), true)
  adapter.fake.clearCommandRecords()
  assert.equal(adapter.fake.getDecodedCommandRecords().length, 0)
})

test('child disposal invalidates native aliases and fresh wrappers can be created', async t => {
  const runtime = await api.createEncosRuntime()
  t.after(() => runtime.dispose())
  const first = runtime.createFakeAdapter({ interfaceName: 'full-wrapper-aliases' })
  const second = runtime.createFakeAdapter({ interfaceName: 'full-wrapper-aliases' })
  first.fake.seedMotor(0, 1, model)
  const busA = first.getBus(0)
  const busB = second.getBus(0)
  const motorA = await busA.getMotor(1, model)
  const motorB = await busB.getMotor(1, model)
  motorA.dispose()
  assert.throws(() => motorB.getStatus(), /invalid|disposed|handle/i)
  const fresh = await busB.getMotor(1, model)
  assert.notEqual(fresh, motorB)
  assert.ok(fresh.getProperties())
  const battery = busB.getBattery(0)
  battery.dispose()
  assert.notEqual(busB.getBattery(0), battery)
  const imu = busB.getImu(0)
  imu.dispose()
  const pms = busB.getPms()
  pms.dispose()
  assert.equal(runtime.deleteBus(busA), true)
  assert.throws(() => fresh.getStatus(), /invalid|disposed|handle/i)
  assert.notEqual(second.getBus(0), busB)
  assert.equal(runtime.deleteAdapterByInterfaceName(first.interfaceName), true)
  assert.equal(first.disposed, true)
  assert.equal(second.disposed, true)
})

test('application logger and CSV writer wrappers expose lifecycle and helper conversion', async t => {
  const { runtime } = await fixture(t)
  assert.equal(api.logLevelFromInt(99), api.LogLevel.Info)
  assert.equal(api.logLevelFromString('WARNING'), api.LogLevel.Warn)
  assert.equal(api.logLevelToString(api.LogLevel.Error), 'error')
  assert.equal(api.logLevelToInt(api.LogLevel.Trace), 0)
  const logger = runtime.createLogger('full-api-log', api.LogLevel.Off)
  assert.equal(logger.name(), 'full-api-log')
  logger.setLevel(api.LogLevel.Off)
  assert.equal(logger.level(), api.LogLevel.Off)
  for (const method of ['trace', 'debug', 'info', 'warn', 'error', 'critical']) logger[method]('value {}', 1)
  logger.flush()
  logger.dispose()
  assert.throws(() => logger.info('closed'), /disposed/)
  const directory = mkdtempSync(join(tmpdir(), 'encos-native-ts-'))
  t.after(() => rmSync(directory, { recursive: true, force: true }))
  const baseName = join(directory, 'data')
  const writer = runtime.createLogWriter(baseName, ['n', 's'])
  writer.write(NaN, 'a,b')
  writer.write(1n, undefined)
  assert.throws(() => writer.write(1), /column|field|count|row/i)
  writer.flush()
  assert.equal(writer.getBaseName(), baseName)
  assert.ok(existsSync(writer.getFileName()))
  writer.dispose()
  assert.throws(() => writer.write(1, 2), /disposed/)
  runtime.clearLoggers()
})


test('setId resolves successfully while another native Promise is queued', async t => {
  const { bus } = await fixture(t)
  const motor = await bus.getMotor(1, model)
  const results = await Promise.allSettled([
    motor.setId(2),
    motor.spdControl({ speed: 0, current: 0, feedbackType: 0 }),
  ])
  assert.deepEqual(results.map(result => result.status), ['fulfilled', 'fulfilled'])
  assert.equal(results[0].value, true)
  assert.equal(motor.index, 2)
  assert.equal(bus.selectMotor(2), motor)
})

test('soft sync retains motion controls while queries, Stop, Brake, IMU and PMS submit immediately', async t => {
  const { adapter, bus } = await fixture(t)
  const motor = await bus.getMotor(1, model)
  const pms = bus.getPms()
  adapter.fake.clearCommandRecords()
  bus.setSyncMode(true)
  await motor.pvtControl({ kp: 1, kd: 1, position: 0, speed: 0, torque: 0, feedbackType: 0 })
  await motor.posControl({ position: 0, speed: 1, current: 1, feedbackType: 0 })
  await motor.spdControl({ speed: 1, current: 1, feedbackType: 0 })
  await motor.curControl({ current: 1, feedbackType: 0 })
  await motor.torControl({ torque: 1, feedbackType: 0 })
  assert.equal(adapter.fake.getRawSentMessages().length, 0)
  assert.ok(Number.isFinite(await motor.getParameter(api.MotorParameter.Position)))
  assert.equal(await motor.setCanTimeout(450), true)
  assert.equal(await motor.getParameter(api.MotorParameter.CanTimeout), 450)
  assert.equal((await motor.stop({ mode: api.MotorStopMode.FullBrake, current: 0, feedbackType: 1 })).noResponse, false)
  assert.equal(await motor.brake(true), true)
  assert.equal(bus.startImu(), true)
  assert.equal(bus.stopImu(), true)
  pms.sendCommand(api.PmsCommand.EnableChannel1)
  const motion = new Set([api.FakeCommandKind.PVTControl, api.FakeCommandKind.PosControl,
    api.FakeCommandKind.SpdControl, api.FakeCommandKind.CurControl, api.FakeCommandKind.TorControl])
  assert.equal(adapter.fake.getDecodedCommandRecords().filter(record => record.motorIndex === 1 && motion.has(record.kind)).length, 0)
  const raw = adapter.fake.getRawSentMessages()
  assert.ok(raw.some(message => message.data.id === 0x18f3fff2))
  assert.ok(raw.some(message => message.data.id === 0x0cf02d5a))
  bus.commit()
  assert.deepEqual(adapter.fake.getDecodedCommandRecords().filter(record => record.motorIndex === 1 && motion.has(record.kind)).map(record => record.kind), Array.from(motion))
})


test('64-byte raw messages pass native entry points and equality checks', async t => {
  const { runtime, adapter } = await fixture(t)
  const data = Array.from({ length: 64 }, (_, i) => i + 1)
  const message = { busIndex: 0, data: { id: 0x123, frameFlags: 6, len: 64, data } }
  adapter.fake.injectMessage(message)
  assert.equal(runtime.manager.dispatchUnknownReceive(adapter, 0, message.data), true)
  assert.equal(api.motorPackMessagesEqual(message.data, { ...message.data, data: [...data] }), true)
  const changed = [...data]
  changed[63] = 0
  assert.equal(api.motorPackMessagesEqual(message.data, { ...message.data, data: changed }), false)
  assert.throws(() => adapter.fake.injectMessage({ ...message, data: { ...message.data, len: 65, data: [...data, 1] } }))
  assert.throws(() => runtime.manager.dispatchUnknownReceive(adapter, 0, { ...message.data, len: 65, data: [...data, 1] }))
})

test('status timeout on every native feedback device', async t => {
  const { adapter, bus } = await fixture(t)
  const motor = await bus.getMotor(1, model)
  const devices = [motor, bus.getBattery(0), bus.getImu(0), bus.getPms(), adapter.getGlove(1)]
  assert.deepEqual(devices.map(d => d.getStatusTimeout()), [0, 1000, 1000, 2000, 0])
  for (const [i, device] of devices.entries()) {
    device.setStatusTimeout(20 + i)
    assert.throws(() => device.setStatusTimeout(-1), RangeError)
  }
  assert.deepEqual(devices.map(d => d.getStatusTimeout()), [20, 21, 22, 23, 24])
})
