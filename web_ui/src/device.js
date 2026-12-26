// Single shared poll of the device's pairing/reachability status, consumed by
// both the nav status pill and the Pairing page. Polls fast while unpaired or
// actively pairing, and slowly once steady; skips network requests while hidden.
import { ref } from "vue"
import { getJSON } from "./api"

export const loaded = ref(false)
export const reachable = ref(true)
export const isPaired = ref(false)
export const isPairing = ref(false)
export const deviceModel = ref(null)
export const deviceId = ref(null)
export const currentFrequency = ref(null)
export const activeFrequency = ref(null)
export const maxDevices = ref(8)
export const devices = ref([])

export const rfParams = ref(null)

export async function loadRfParams() {
  try {
    rfParams.value = await getJSON("rf-params")
  } catch (e) {
    /* leave previous value */
  }
}

const FAST_MS = 2000
const SLOW_MS = 10000

let started = false
let timer = null

async function poll() {
  clearTimeout(timer)
  if (!document.hidden) {
    try {
      const d = await getJSON("pairing-status")
      isPaired.value = !!d.isPaired
      isPairing.value = !!d.isPairing
      deviceModel.value = d.deviceModel
      deviceId.value = d.deviceId
      currentFrequency.value = d.currentFrequency
      activeFrequency.value = d.activeFrequency ?? d.currentFrequency
      maxDevices.value = d.maxDevices ?? 8
      devices.value = Array.isArray(d.devices) ? d.devices : []
      reachable.value = true
    } catch (e) {
      reachable.value = false
    } finally {
      loaded.value = true
    }
  }
  const fast = !isPaired.value || isPairing.value
  timer = setTimeout(poll, fast ? FAST_MS : SLOW_MS)
}

export function startDevicePolling() {
  if (started) return
  started = true
  poll()
}

export function refreshDeviceStatus() {
  if (!started) {
    startDevicePolling()
    return
  }
  clearTimeout(timer)
  poll()
}

export function markUnpaired() {
  isPaired.value = false
  isPairing.value = true
  deviceModel.value = null
  deviceId.value = null
  currentFrequency.value = null
  devices.value = []
  if (started) {
    clearTimeout(timer)
    timer = setTimeout(poll, FAST_MS)
  }
}
