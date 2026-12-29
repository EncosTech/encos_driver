// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

import type { BusWrapper } from './bus.js'

/** 外部设备插件的原生句柄。操作名及参数由插件定义。 */
export class DeviceWrapper {
  disposed = false

  constructor(readonly bus: BusWrapper, readonly handle: number) {}

  invoke<T = unknown>(operation: string, parameters: Record<string, unknown> = {}): T {
    this.#assertLive()
    return this.bus.runtime._invoke('device.invoke', { handle: this.handle, operation, parameters })
  }

  async invokeAsync<T = unknown>(operation: string, parameters: Record<string, unknown> = {}): Promise<T> {
    this.#assertLive()
    return this.bus.runtime._invokeAsync('device.invoke', { handle: this.handle, operation, parameters })
  }

  dispose(): void {
    if (this.disposed) return
    this.#assertLive()
    this.bus.runtime._invoke('device.dispose', { handle: this.handle })
    this.disposed = true
    this.bus._forgetDevice(this.handle)
  }

  #assertLive(): void {
    this.bus.adapter._assertLiveForChild()
    if (this.disposed || this.bus.disposed) throw new Error('device is disposed')
  }
}
