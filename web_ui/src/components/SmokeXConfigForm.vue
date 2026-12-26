<template>
  <div id="smoke-x-config-form" class="vl-parent">
    <loading
      v-model:active="isLoading"
      color="var(--brand-amber)"
      background-color="var(--bg)"
      :opacity="0.9"
      :z-index="490"
    />

    <section class="panel-card">
      <div class="card-head">
        <div class="card-title">
          Paired Units ({{ devices.length }}/{{ maxDevices }})
        </div>
        <button
          v-if="!isPairing && devices.length < maxDevices"
          type="button"
          class="btn-primary"
          @click="startPair"
        >
          Pair unit
        </button>
        <button
          v-else-if="isPairing && devices.length > 0"
          type="button"
          class="btn-secondary"
          @click="cancelPair"
        >
          Cancel pairing
        </button>
      </div>

      <div v-if="isPairing" class="pair-banner">
        <img :src="image" class="sync-img" alt="Smoke X sync button" />
        <p>
          Scanning 915 / 920 MHz. Press and hold <b>SYNC</b> on the Smoke X base
          until "SYNC" appears. Existing paired units stay intact.
        </p>
      </div>

      <div v-if="devices.length" class="unit-list">
        <div v-for="u in devices" :key="u.deviceId" class="unit-row">
          <div class="unit-main">
            <div class="unit-title">
              <strong>{{ u.name || `Unit ${u.slot + 1}` }}</strong>
              <span class="unit-badge">{{ u.deviceModel }}</span>
              <span
                class="unit-badge"
                :class="u.locked ? 'badge-ok' : 'badge-wait'"
              >
                {{ u.locked ? "Locked" : "Waiting" }}
              </span>
            </div>
            <div class="unit-meta">
              <span>ID {{ u.deviceId }}</span>
              <span>{{ (u.frequency / 1000000).toFixed(3) }} MHz</span>
              <span v-if="u.hasData">{{ u.rssi }} dBm</span>
              <span v-if="u.lastRxAgeMs >= 0">
                {{ Math.round(u.lastRxAgeMs / 1000) }}s ago
              </span>
            </div>
          </div>
          <div class="unit-actions">
            <button
              type="button"
              class="btn-secondary"
              @click="renameUnit(u)"
            >
              Rename
            </button>
            <button
              type="button"
              class="btn-danger"
              @click="unpairUnit(u)"
            >
              Unpair
            </button>
          </div>
        </div>
      </div>

      <p v-if="devices.length && !isPairing && devices.length < maxDevices" class="muted">
        Hold <b>SYNC</b> on any new Smoke X base to add it automatically in the
        background, or tap <b>Pair unit</b> for immediate scanning.
      </p>

      <p v-else-if="!devices.length && !isLoading && !isPairing" class="muted">
        No Smoke X units paired yet.
      </p>
    </section>

    <div v-if="rfParams" class="panel-card">
      <div class="card-title">RF Parameters</div>
      <div class="rf-grid">
        <span>Active Frequency</span>
        <span>{{ ((activeFrequency || rfParams.frequency) / 1000000).toPrecision(6) }} MHz</span>
        <span>Spreading Factor</span><span>{{ rfParams.spreadingFactor }}</span>
        <span>Bandwidth</span><span>{{ rfParams.bandwidth }}</span>
        <span>Coding Rate</span><span>4/{{ rfParams.codingRate }}</span>
        <span>TX Power</span><span>{{ rfParams.txPower }} dBm</span>
        <span>Sync Word</span>
        <span>0x{{ rfParams.syncWord.toString(16) }}</span>
        <span>CRC</span><span>{{ rfParams.enableCRC ? "on" : "off" }}</span>
      </div>
      <div class="rf-links">
        <router-link to="/radio" class="advanced-link">
          Live Radio Tuner &rarr;
        </router-link>
        <router-link to="/lora" class="advanced-link">
          Advanced RF settings &rarr;
        </router-link>
      </div>
    </div>

    <section v-if="otaInfo" class="panel-card">
      <div class="card-title">Firmware Update (Wi-Fi OTA)</div>
      <div class="rf-grid">
        <span>Running Slot</span><span>{{ otaInfo.runningPartition }}</span>
        <span>Version</span><span>{{ otaInfo.version || "dev" }}</span>
        <span>Built</span><span>{{ otaInfo.compileDate }} {{ otaInfo.compileTime }}</span>
        <span>OTA Ready</span><span>{{ otaInfo.otaSupported ? `Yes (${otaInfo.nextPartition})` : "No (USB required)" }}</span>
      </div>
      <div v-if="otaInfo.otaSupported" class="ota-controls">
        <label class="ota-upload">
          <span>Firmware (.bin)</span>
          <input
            type="file"
            accept=".bin"
            :disabled="otaBusy"
            @change="uploadOta($event, 'ota/app', 'Firmware')"
          />
        </label>
        <label class="ota-upload">
          <span>Web UI (storage.bin)</span>
          <input
            type="file"
            accept=".bin"
            :disabled="otaBusy"
            @change="uploadOta($event, 'ota/spiffs', 'Web UI')"
          />
        </label>
        <p v-if="otaStatus" class="muted">{{ otaStatus }}</p>
      </div>
    </section>
  </div>
</template>

<script>
import { getJSON, postJSON } from "../api"
import { computed } from "vue"
import Loading from "vue-loading-overlay"
import "vue-loading-overlay/dist/css/index.css"
import Img1 from "/src/sync_button.png"
import { notify } from "../toasts"
import { confirm } from "../confirm"
import {
  loaded,
  isPaired,
  isPairing,
  devices,
  maxDevices,
  activeFrequency,
  rfParams,
  loadRfParams,
  refreshDeviceStatus,
} from "../device"

export default {
  name: "SmokeXConfigForm",
  components: { Loading },
  setup() {
    return {
      isPaired,
      isPairing,
      devices,
      maxDevices,
      activeFrequency,
      rfParams,
      isLoading: computed(() => !loaded.value),
    }
  },
  data() {
    return {
      image: Img1,
      otaInfo: null,
      otaBusy: false,
      otaStatus: "",
    }
  },
  mounted() {
    loadRfParams()
    this.loadOtaInfo()
  },
  methods: {
    async loadOtaInfo() {
      try {
        this.otaInfo = await getJSON("ota/info")
      } catch (e) {
        this.otaInfo = null
      }
    },
    async startPair() {
      try {
        await postJSON("cmd", { command: "pair" })
        refreshDeviceStatus()
        notify("Listening for a Smoke X base in SYNC mode")
      } catch (e) {
        notify("Failed to start pairing", "error")
      }
    },
    async cancelPair() {
      try {
        await postJSON("cmd", { command: "cancelPair" })
        refreshDeviceStatus()
        notify("Pairing canceled")
      } catch (e) {
        notify("Failed to cancel pairing", "error")
      }
    },
    async renameUnit(unit) {
      const next = window.prompt(
        `Label for ${unit.deviceId} (leave blank for default):`,
        unit.name || ""
      )
      if (next === null) return
      try {
        await postJSON("cmd", {
          command: "rename",
          deviceId: unit.deviceId,
          name: next.trim().slice(0, 23),
        })
        refreshDeviceStatus()
        notify("Unit label updated")
      } catch (e) {
        notify("Failed to rename unit", "error")
      }
    },
    async unpairUnit(unit) {
      const ok = await confirm(
        `Unpair ${unit.name || unit.deviceId} (${unit.deviceModel})? Other paired units are unaffected.`,
        { confirmLabel: "Unpair", danger: true }
      )
      if (!ok) return
      try {
        await postJSON("cmd", { command: "unpair", deviceId: unit.deviceId })
        refreshDeviceStatus()
        notify(`Unpaired ${unit.deviceId}`)
      } catch (e) {
        notify("Failed to unpair", "error")
      }
    },
    async uploadOta(event, endpoint, label) {
      const file = event.target.files?.[0]
      if (!file) return
      const ok = await confirm(
        `Flash ${label} (${file.name}, ${Math.round(file.size / 1024)} KB) and restart?`,
        { confirmLabel: "Flash", danger: true }
      )
      if (!ok) {
        event.target.value = ""
        return
      }
      this.otaBusy = true
      this.otaStatus = `Uploading ${file.name}…`
      try {
        const res = await fetch(endpoint, {
          method: "POST",
          headers: { "Content-Type": "application/octet-stream" },
          body: file,
        })
        if (!res.ok) throw new Error(await res.text())
        this.otaStatus = `${label} flashed — device restarting…`
        notify(`${label} flashed; restarting`)
      } catch (e) {
        this.otaStatus = `Upload failed: ${e.message}`
        notify(`${label} OTA failed`, "error")
      } finally {
        this.otaBusy = false
        event.target.value = ""
      }
    },
  },
}
</script>

<style scoped>
.panel-card {
  width: calc(100% - 2em);
  max-width: 560px;
  box-sizing: border-box;
  margin: 1em auto;
  padding: 1.25em 1.5em;
  background: var(--surface);
  color: var(--text);
  border: 1px solid var(--border);
  border-radius: 0.5em;
  box-shadow: 0 0 1em var(--shadow);
  font-family: Avenir, Helvetica, Arial, sans-serif;
}
.card-head {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: 0.75em;
  margin-bottom: 0.9em;
}
.card-title {
  font-weight: bold;
  margin-bottom: 0.6em;
}
.card-head .card-title {
  margin-bottom: 0;
}
.pair-banner {
  border: 1px solid var(--brand-amber);
  border-radius: 0.45em;
  padding: 0.75em 1em;
  margin-bottom: 1em;
  font-size: 0.9em;
}
.sync-img {
  display: block;
  margin: 0 auto 0.6em;
  width: 65%;
}
.unit-list {
  display: flex;
  flex-direction: column;
  gap: 0.65em;
}
.unit-row {
  display: flex;
  flex-wrap: wrap;
  align-items: center;
  justify-content: space-between;
  gap: 0.6em;
  padding: 0.7em 0.85em;
  border: 1px solid var(--border);
  border-radius: 0.45em;
}
.unit-title {
  display: flex;
  align-items: center;
  gap: 0.45em;
  flex-wrap: wrap;
}
.unit-meta {
  display: flex;
  gap: 0.7em;
  flex-wrap: wrap;
  margin-top: 0.25em;
  font-size: 0.82em;
  color: var(--text-muted);
  font-variant-numeric: tabular-nums;
}
.unit-badge {
  font-size: 0.72em;
  font-weight: bold;
  padding: 0.1em 0.5em;
  border-radius: 1em;
  background: var(--border);
  color: var(--text);
}
.badge-ok {
  background: var(--pill-ok-bg);
  color: var(--pill-ok-fg);
}
.badge-wait {
  background: var(--border);
  color: var(--text-muted);
}
.unit-actions {
  display: flex;
  gap: 0.45em;
}
.btn-primary,
.btn-secondary,
.btn-danger {
  border-radius: 0.35em;
  padding: 0.38em 0.75em;
  font-size: 0.82em;
  font-weight: bold;
  cursor: pointer;
  border: 1px solid var(--border);
}
.btn-primary {
  background: var(--brand-amber);
  border-color: var(--brand-amber);
  color: #16181d;
}
.btn-secondary {
  background: transparent;
  color: var(--text);
}
.btn-danger {
  background: transparent;
  border-color: #c62828;
  color: #ef4444;
}
.rf-grid {
  display: grid;
  grid-template-columns: 1fr auto;
  gap: 0.35em 1em;
  font-size: 0.9em;
}
.rf-grid span:nth-child(odd) {
  color: var(--text-muted);
}
.rf-grid span:nth-child(even) {
  text-align: right;
  font-variant-numeric: tabular-nums;
}
.rf-links {
  display: flex;
  flex-wrap: wrap;
  gap: 0.6em 1.25em;
  margin-top: 1em;
}
.advanced-link {
  display: inline-block;
  color: var(--brand-amber);
  font-weight: bold;
  text-decoration: none;
  font-size: 0.85em;
}
.ota-controls {
  display: flex;
  flex-direction: column;
  gap: 0.65em;
  margin-top: 0.9em;
  padding-top: 0.8em;
  border-top: 1px solid var(--border);
}
.ota-upload {
  display: flex;
  flex-direction: column;
  gap: 0.25em;
  font-size: 0.85em;
  color: var(--text-muted);
}
.muted {
  color: var(--text-muted);
  font-size: 0.88em;
  margin: 0.4em 0 0;
}
</style>
