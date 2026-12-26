<template>
  <div class="tuner-page">
    <div class="stereo-chassis">
      <!-- Top faceplate bar: VFD frequency readout, mode LEDs, S-meter, controls -->
      <div class="faceplate-top">
        <div class="vfd-well">
          <div class="vfd-band">900 ISM · LORA</div>
          <div class="vfd-freq-row">
            <span class="vfd-freq">{{ displayFreqMhz }}</span>
            <span class="vfd-unit">MHz</span>
          </div>
          <div class="vfd-sub">
            <span class="vfd-mode-text">{{ activeTargetLabel }}</span>
          </div>
        </div>

        <div class="led-bank">
          <div class="led-row">
            <span class="led-lamp" :class="{ on: mode === 'locked_rx', green: true }">
              <i class="led-dot" />LOCKED
            </span>
            <span class="led-lamp" :class="{ on: mode === 'bg_sync', blue: true }">
              <i class="led-dot" />BG SYNC
            </span>
            <span class="led-lamp" :class="{ on: mode === 'acquire', amber: true }">
              <i class="led-dot" />ACQ
            </span>
            <span
              class="led-lamp"
              :class="{
                on: mode === 'pair_scan' || mode === 'pair_wait',
                gold: true,
              }"
            >
              <i class="led-dot" />PAIR
            </span>
            <span class="led-lamp" :class="{ on: rxFlash, red: true }">
              <i class="led-dot" />RX
            </span>
          </div>

          <div class="smeter-wrap" :title="lastRssiText">
            <span class="smeter-lbl">SIG</span>
            <div class="smeter-bars" aria-label="Signal strength meter">
              <span
                v-for="n in 12"
                :key="n"
                class="smeter-seg"
                :class="[
                  n <= smeterLevel ? 'lit' : '',
                  n <= 6 ? 's-low' : n <= 9 ? 's-mid' : 's-hi',
                ]"
              />
            </div>
            <span class="smeter-val">{{ lastRssiShort }}</span>
          </div>
        </div>

        <div class="deck-controls">
          <button
            type="button"
            class="deck-btn"
            :class="{ active: !paused }"
            @click="paused = !paused"
          >
            {{ paused ? "RESUME" : "LIVE" }}
          </button>
          <div class="deck-stats">
            <span>{{ hopCount }} hops</span>
            <span>{{ rxCount }} pkts</span>
          </div>
        </div>
      </div>

      <!-- Main recessed 1985 glass dial + floating WoW combat-text stage -->
      <div class="dial-stage">
        <!-- Floating combat numbers rise straight out of the tuned frequency -->
        <div class="combat-layer" aria-live="polite">
          <div
            v-for="pop in pops"
            :key="pop.id"
            class="combat-pop"
            :class="[`pop-${pop.style}`, { 'pop-crit': pop.crit }]"
            :style="{
              left: `${pop.xPct}%`,
              '--dx': `${pop.dx}px`,
              '--rise': `${pop.rise}px`,
            }"
          >
            <div class="pop-main">{{ pop.main }}</div>
            <div v-if="pop.sub" class="pop-sub">{{ pop.sub }}</div>
          </div>
        </div>

        <!-- Recessed illuminated acrylic dial window -->
        <div class="dial-glass" :class="{ 'rx-pulse': rxFlash }">
          <div class="dial-bulb-glow" />

          <!-- Subtle phosphor trail left behind whenever the needle jumps -->
          <div
            v-if="trail"
            :key="trail.id"
            class="needle-trail"
            :style="{
              left: `${trail.left}%`,
              width: `${trail.width}%`,
            }"
          />

          <!-- Expanding impact ring right on the rail when a packet lands -->
          <div
            v-for="ring in rings"
            :key="ring.id"
            class="impact-ring"
            :class="`ring-${ring.style}`"
            :style="{ left: `${ring.xPct}%` }"
          />

          <!-- Major & minor frequency ticks (902..928 MHz) -->
          <div class="dial-scale">
            <div
              v-for="tick in scaleTicks"
              :key="tick.mhz"
              class="scale-tick"
              :class="{ major: tick.major, mid: tick.mid }"
              :style="{ left: `${tick.pct}%` }"
            >
              <span v-if="tick.label" class="scale-num">{{ tick.mhz }}</span>
            </div>
          </div>

          <!-- Horizontal brass tuning string / rail -->
          <div class="dial-rail" />

          <!-- SYNC beacon markers (915 MHz X4, 920 MHz X2) -->
          <div
            v-for="s in syncStations"
            :key="s.freq"
            class="station-pin pin-sync"
            :class="{ active: isTunedTo(s.freq) }"
            :style="{ left: `${freqToPct(s.freq)}%` }"
          >
            <span class="pin-stem" />
            <span class="pin-tag">{{ s.label }}</span>
          </div>

          <!-- Paired Smoke X unit station markers -->
          <div
            v-for="u in units"
            :key="u.deviceId"
            class="station-pin pin-unit"
            :class="{
              active: isTunedTo(u.frequency),
              imminent: unitImminent(u),
              locked: u.locked,
            }"
            :style="{ left: `${freqToPct(u.frequency)}%` }"
          >
            <span class="pin-tag">
              {{ u.name || u.deviceId }}
              <em v-if="unitCountdownText(u)" class="pin-cd">
                {{ unitCountdownText(u) }}
              </em>
            </span>
            <span class="pin-stem" />
          </div>

          <!-- Glowing 1985 orange-red sliding needle -->
          <div
            class="tuner-needle"
            :style="{ left: `${needlePct}%` }"
            :title="`${displayFreqMhz} MHz`"
          >
            <div class="needle-cap" />
            <div class="needle-bar" />
            <div class="needle-tip" />
          </div>

          <!-- Pending SYNC pair target marker -->
          <div
            v-if="pairPendingFreq"
            class="station-pin pin-pending"
            :style="{ left: `${freqToPct(pairPendingFreq)}%` }"
          >
            <span class="pin-tag">NEW {{ pairPendingId }}</span>
            <span class="pin-stem" />
          </div>
        </div>
      </div>

      <!-- 1985 push-button presets along the bottom bezel -->
      <div class="preset-bar">
        <div
          v-for="u in units"
          :key="u.deviceId"
          class="preset-key"
          :class="{
            active: isTunedTo(u.frequency),
            imminent: unitImminent(u),
          }"
        >
          <span class="preset-led" />
          <div class="preset-head">
            <span class="preset-num">{{ u.slot + 1 }}</span>
            <span class="preset-name">{{ u.name || u.deviceId }}</span>
            <span class="preset-model">{{ u.deviceModel }}</span>
          </div>
          <div class="preset-meta">
            <span>{{ (u.frequency / 1e6).toFixed(1) }}</span>
            <span v-if="u.hasData">{{ u.rssi }} dBm</span>
            <span>{{ unitCountdownText(u) || (u.locked ? "LOCK" : "ACQ") }}</span>
          </div>
          <div class="preset-progress">
            <div
              class="preset-progress-fill"
              :style="{ width: `${unitWindowFill(u)}%` }"
            />
          </div>
        </div>

        <div
          v-for="s in syncStations"
          :key="s.freq"
          class="preset-key preset-sync"
          :class="{ active: isTunedTo(s.freq) }"
        >
          <span class="preset-led" />
          <div class="preset-head">
            <span class="preset-num">{{ s.short }}</span>
            <span class="preset-name">{{ s.label }}</span>
          </div>
          <div class="preset-meta">
            <span>{{ (s.freq / 1e6).toFixed(1) }} MHz</span>
            <span>AUTO</span>
          </div>
        </div>
      </div>
    </div>

    <!-- Compact recent hits ribbon (tap any pill for packet details) -->
    <section class="hits-panel">
      <div class="hits-head">
        <span class="hits-title">Recent RF Hits</span>
        <span v-if="offline" class="hits-warn">Receiver unreachable…</span>
        <label class="hits-toggle">
          <input v-model="showHops" type="checkbox" />
          <span>Show hops</span>
        </label>
      </div>

      <div v-if="visibleHits.length" class="hits-list">
        <button
          v-for="ev in visibleHits"
          :key="ev.seq"
          type="button"
          class="hit-row"
          :class="[`hit-${ev.kind}`, { expanded: expandedSeq === ev.seq }]"
          @click="expandedSeq = expandedSeq === ev.seq ? null : ev.seq"
        >
          <span class="hit-badge">{{ kindBadge(ev) }}</span>
          <span class="hit-freq">{{ (ev.freq / 1e6).toFixed(3) }} MHz</span>
          <span class="hit-label">{{ hitHeadline(ev) }}</span>
          <span v-if="ev.rssi" class="hit-rssi">{{ ev.rssi }} dBm</span>
          <span class="hit-age">{{ formatAge(ev.localTs) }}</span>

          <div v-if="expandedSeq === ev.seq" class="hit-details">
            <span v-if="ev.deviceId">ID {{ ev.deviceId }}</span>
            <span v-if="ev.targetFreq">
              Target {{ (ev.targetFreq / 1e6).toFixed(3) }} MHz
            </span>
            <span v-if="ev.snr !== undefined">SNR {{ ev.snr }} dB</span>
            <span v-if="ev.size">{{ ev.size }} B</span>
            <span v-if="ev.detail">{{ ev.detail }}</span>
            <span>#{{ ev.seq }}</span>
          </div>
        </button>
      </div>
      <div v-else class="hits-empty">Listening on 902–928 MHz…</div>
    </section>
  </div>
</template>

<script setup>
import { computed, onMounted, onUnmounted, ref } from "vue"
import { getJSON } from "../api"

const BAND_MIN = 902000000
const BAND_MAX = 928000000
const POLL_MS = 400
const TICK_MS = 200
const POP_TTL_MS = 2700
const RING_TTL_MS = 950
const MAX_HITS = 24

const activeFreq = ref(915000000)
const prevFreq = ref(null)
const mode = ref("idle")
const modeSlot = ref(-1)
const hopCount = ref(0)
const rxCount = ref(0)
const pairPendingId = ref("")
const pairPendingFreq = ref(0)
const leadMs = ref(2500)
const units = ref([])
const offline = ref(false)
const paused = ref(false)
const showHops = ref(false)
const expandedSeq = ref(null)

const nowTick = ref(Date.now())
const lastPollAt = ref(Date.now())
const lastRssi = ref(null)
const lastRssiAt = ref(0)
const rxFlash = ref(false)

const pops = ref([])
const rings = ref([])
const trail = ref(null)
const recentEvents = ref([])

let lastSeq = 0
let popId = 0
let pollTimer = null
let tickTimer = null
let flashTimer = null
let trailTimer = null
let alive = false

const syncStations = [
  { freq: 915000000, label: "X4 SYNC", short: "S4" },
  { freq: 920000000, label: "X2 SYNC", short: "S2" },
]

const scaleTicks = computed(() => {
  const out = []
  for (let mhz = 902; mhz <= 928; mhz += 0.5) {
    const major = mhz % 2 === 0
    const mid = !major && mhz % 1 === 0
    out.push({
      mhz,
      major,
      mid,
      label: mhz % 4 === 2, // 902, 906, 910, 914, 918, 922, 926
      pct: freqToPct(mhz * 1e6),
    })
  }
  return out
})

function freqToPct(freq) {
  const clamped = Math.max(BAND_MIN, Math.min(BAND_MAX, freq || 915000000))
  const norm = (clamped - BAND_MIN) / (BAND_MAX - BAND_MIN)
  return 3 + norm * 94
}

const needlePct = computed(() => freqToPct(activeFreq.value))

const displayFreqMhz = computed(() =>
  (activeFreq.value / 1e6).toFixed(3)
)

const activeTargetLabel = computed(() => {
  if (mode.value === "locked_rx" && modeSlot.value >= 0) {
    const u = units.value.find((x) => x.slot === modeSlot.value)
    return u ? `RX WINDOW · ${u.name || u.deviceId}` : "LOCKED RX"
  }
  if (mode.value === "bg_sync") {
    return activeFreq.value === 920000000
      ? "BG SYNC · X2 LISTEN"
      : "BG SYNC · X4 LISTEN"
  }
  if (mode.value === "pair_scan") return "PAIRING · SCANNING SYNC"
  if (mode.value === "pair_wait") {
    return `PAIRING · WAIT ${pairPendingId.value || "DATA"}`
  }
  if (mode.value === "acquire" && modeSlot.value >= 0) {
    const u = units.value.find((x) => x.slot === modeSlot.value)
    return u ? `ACQUIRING · ${u.name || u.deviceId}` : "ACQUIRING"
  }
  if (mode.value === "park") return "PARKED"
  return "STANDBY"
})

// Smoothly decay the S-meter over 4.5s after a packet lands
const smeterLevel = computed(() => {
  if (lastRssi.value === null) return 0
  const age = nowTick.value - lastRssiAt.value
  const decay = Math.max(0, 1 - age / 4500)
  if (decay <= 0.05) return 0
  const norm = Math.max(0, Math.min(1, (lastRssi.value + 120) / 72))
  return Math.max(1, Math.round(norm * 12 * decay))
})

const lastRssiShort = computed(() => {
  if (lastRssi.value === null) return "-- dBm"
  return `${lastRssi.value} dBm`
})

const lastRssiText = computed(() =>
  lastRssi.value === null ? "No signal yet" : `Last packet RSSI: ${lastRssi.value} dBm`
)

function isTunedTo(freq) {
  return Math.abs((activeFreq.value || 0) - freq) < 50000
}

function unitNextInMs(u) {
  if (!u.locked || u.nextRxInMs === null || u.nextRxInMs === undefined) {
    return null
  }
  const elapsed = nowTick.value - lastPollAt.value
  return u.nextRxInMs - elapsed
}

function unitImminent(u) {
  const ms = unitNextInMs(u)
  return ms !== null && ms <= leadMs.value + 500 && ms >= -4500
}

function unitCountdownText(u) {
  const ms = unitNextInMs(u)
  if (ms === null) return ""
  if (ms <= 200) return "DUE"
  return `${(ms / 1000).toFixed(ms < 5000 ? 1 : 0)}s`
}

function unitWindowFill(u) {
  const ms = unitNextInMs(u)
  const period = u.periodMs || 30300
  if (ms === null) return 0
  const done = 1 - Math.max(0, Math.min(1, ms / period))
  return Math.round(done * 100)
}

function triggerTrail(fromFreq, toFreq) {
  if (!fromFreq || !toFreq || fromFreq === toFreq) return
  const a = freqToPct(fromFreq)
  const b = freqToPct(toFreq)
  trail.value = {
    id: ++popId,
    left: Math.min(a, b),
    width: Math.max(1.5, Math.abs(b - a)),
  }
  clearTimeout(trailTimer)
  trailTimer = setTimeout(() => {
    trail.value = null
  }, 650)
}

function triggerRxFlash(rssi) {
  if (typeof rssi === "number" && rssi < 0) {
    lastRssi.value = rssi
    lastRssiAt.value = Date.now()
  }
  rxFlash.value = true
  clearTimeout(flashTimer)
  flashTimer = setTimeout(() => {
    rxFlash.value = false
  }, 480)
}

function spawnPop(ev) {
  const xPct = Math.max(8, Math.min(92, freqToPct(ev.freq)))
  const id = ++popId
  // Deterministic spread so stacked packets fan cleanly like WoW combat text
  const spread = ((id % 5) - 2) * 18
  const rise = 95 + (id % 3) * 18

  let main = ""
  let sub = ""
  let style = "gold"
  let crit = false

  if (ev.kind === "rx_data") {
    const firstTemp = ((ev.detail || "").split(" / ")[0] || "").replace(
      /([FC])$/,
      "°$1"
    )
    main = ev.isNew ? `PAIRED! ${firstTemp}` : firstTemp || `${ev.size || 0}B`
    sub = `${ev.label || ev.deviceId}${ev.rssi ? ` · ${ev.rssi} dBm` : ""}`
    style = ev.isNew ? "crit" : "gold"
    crit = !!ev.isNew || (typeof ev.rssi === "number" && ev.rssi >= -62)
  } else if (ev.kind === "rx_sync") {
    const tgt = ev.targetFreq ? `${(ev.targetFreq / 1e6).toFixed(1)} MHz` : ""
    main = `SYNC! ${tgt}`.trim()
    sub = `${ev.deviceId || "NEW UNIT"}${ev.rssi ? ` · ${ev.rssi} dBm` : ""}`
    style = "sync"
    crit = true
  } else if (ev.kind === "tx_ack") {
    main = "ACK TX →"
    sub = ev.deviceId || ""
    style = "ack"
    crit = false
  } else if (ev.kind === "rx_unpaired") {
    main = "UNPAIRED"
    sub = `${ev.deviceId || "?"}${ev.rssi ? ` · ${ev.rssi} dBm` : ""}`
    style = "warn"
  } else {
    main = `${ev.size || "?"}B RAW`
    sub = ev.rssi ? `${ev.rssi} dBm` : ev.detail || ""
    style = "warn"
  }

  pops.value.push({ id, xPct, dx: spread, rise, main, sub, style, crit })
  if (pops.value.length > 14) pops.value.shift()

  rings.value.push({ id, xPct, style })
  if (rings.value.length > 8) rings.value.shift()

  setTimeout(() => {
    pops.value = pops.value.filter((p) => p.id !== id)
  }, POP_TTL_MS)
  setTimeout(() => {
    rings.value = rings.value.filter((r) => r.id !== id)
  }, RING_TTL_MS)
}

function ingestEvents(events, isInitial) {
  if (!Array.isArray(events) || !events.length) return
  const now = Date.now()
  let lastHopFreq = activeFreq.value
  for (const ev of events) {
    const stamped = { ...ev, localTs: now }
    recentEvents.value.unshift(stamped)
    if (recentEvents.value.length > MAX_HITS) {
      recentEvents.value.pop()
    }
    if (isInitial) continue

    if (ev.kind === "tune") {
      triggerTrail(lastHopFreq, ev.freq)
      lastHopFreq = ev.freq
    } else {
      triggerRxFlash(ev.rssi)
      spawnPop(ev)
    }
  }
}

const visibleHits = computed(() =>
  recentEvents.value
    .filter((ev) => showHops.value || ev.kind !== "tune")
    .slice(0, 10)
)

function kindBadge(ev) {
  switch (ev.kind) {
    case "rx_data":
      return ev.isNew ? "NEW" : "DATA"
    case "rx_sync":
      return "SYNC"
    case "tx_ack":
      return "ACK"
    case "rx_unpaired":
      return "UNPAIRED"
    case "rx_unknown":
      return "RAW"
    default:
      return "TUNE"
  }
}

function hitHeadline(ev) {
  if (ev.kind === "tune") {
    return `${(ev.detail || "").toUpperCase()}${ev.label ? ` · ${ev.label}` : ""}`
  }
  if (ev.kind === "rx_sync") {
    const tgt = ev.targetFreq ? ` → ${(ev.targetFreq / 1e6).toFixed(3)} MHz` : ""
    return `${ev.deviceId || "unit"}${tgt}`
  }
  return `${ev.label || ev.deviceId || "packet"}${ev.detail ? ` · ${ev.detail}` : ""}`
}

function formatAge(ts) {
  const s = Math.max(0, Math.floor((nowTick.value - ts) / 1000))
  if (s < 2) return "now"
  if (s < 60) return `${s}s`
  return `${Math.floor(s / 60)}m ${s % 60}s`
}

async function poll() {
  if (!alive) return
  if (!document.hidden && !paused.value) {
    try {
      const qs = lastSeq > 0 ? `?since=${lastSeq}` : ""
      const d = await getJSON(`radio-debug${qs}`)
      const isInitial = lastSeq === 0
      if (typeof d.seq === "number" && d.seq < lastSeq) {
        lastSeq = 0
        recentEvents.value = []
      }
      if (d.activeFrequency && d.activeFrequency !== activeFreq.value) {
        if (!isInitial) triggerTrail(activeFreq.value, d.activeFrequency)
        prevFreq.value = activeFreq.value
        activeFreq.value = d.activeFrequency
      }
      mode.value = d.mode || "idle"
      modeSlot.value = typeof d.modeSlot === "number" ? d.modeSlot : -1
      hopCount.value = d.hopCount ?? 0
      rxCount.value = d.rxCount ?? 0
      pairPendingId.value = d.pairPendingId || ""
      pairPendingFreq.value = d.pairPendingFreq || 0
      leadMs.value = d.leadMs || 2500
      units.value = Array.isArray(d.units) ? d.units : []
      lastPollAt.value = Date.now()
      ingestEvents(d.events, isInitial)
      if (typeof d.seq === "number") lastSeq = d.seq
      offline.value = false
    } catch (e) {
      offline.value = true
    }
  }
  if (alive) {
    pollTimer = setTimeout(poll, POLL_MS)
  }
}

onMounted(() => {
  alive = true
  poll()
  tickTimer = setInterval(() => {
    nowTick.value = Date.now()
  }, TICK_MS)
})

onUnmounted(() => {
  alive = false
  clearTimeout(pollTimer)
  clearInterval(tickTimer)
  clearTimeout(flashTimer)
  clearTimeout(trailTimer)
})
</script>

<style scoped>
/* Warm 1985 car stereo bezel + WoW palette (zero teal) */
.tuner-page {
  --chassis-bg: #171713;
  --chassis-face: #22221d;
  --chassis-line: #414139;
  --dial-bg: #0c0b09;
  --ink: #e9e5db;
  --muted: #b8b4aa;
  --gold: #e3cf9a;
  --amber: #f59e0b;
  --amber-hot: #ffbe2e;
  --needle: #ff5a36;
  --blue: #b0caff;
  --lime: #a6d96a;
  --coral: #ef8c99;

  max-width: 820px;
  margin: 1rem auto 2rem;
  padding: 0 0.75rem;
  box-sizing: border-box;
  font-family: ui-monospace, SFMono-Regular, Menlo, Consolas, monospace;
  font-variant-numeric: tabular-nums;
}

.stereo-chassis {
  background: linear-gradient(180deg, #25241f 0%, var(--chassis-bg) 14%, #141410 100%);
  border: 2px solid var(--chassis-line);
  border-radius: 10px;
  padding: 0.9rem;
  color: var(--ink);
  box-shadow:
    inset 0 1px 0 rgba(233, 229, 219, 0.1),
    0 12px 28px rgba(0, 0, 0, 0.45);
}

/* --- Top faceplate strip --- */
.faceplate-top {
  display: grid;
  grid-template-columns: auto 1fr auto;
  gap: 0.85rem;
  align-items: center;
  margin-bottom: 0.75rem;
}

.vfd-well {
  background: #0a0907;
  border: 1px solid #35332b;
  border-radius: 6px;
  padding: 0.45rem 0.75rem;
  box-shadow: inset 0 2px 8px rgba(0, 0, 0, 0.85);
  min-width: 168px;
}

.vfd-band {
  font-size: 0.62rem;
  letter-spacing: 0.14em;
  color: var(--muted);
}

.vfd-freq-row {
  display: flex;
  align-items: baseline;
  gap: 0.35rem;
  line-height: 1.05;
  margin: 0.1rem 0;
}

.vfd-freq {
  font-size: 1.9rem;
  font-weight: 800;
  letter-spacing: 0.04em;
  color: var(--amber-hot);
  text-shadow: 0 0 12px rgba(245, 158, 11, 0.55);
}

.vfd-unit {
  font-size: 0.72rem;
  color: var(--gold);
  font-weight: 700;
}

.vfd-sub {
  font-size: 0.68rem;
  letter-spacing: 0.06em;
  color: var(--gold);
  white-space: nowrap;
  overflow: hidden;
  text-overflow: ellipsis;
  max-width: 210px;
}

/* Mode LEDs + S-meter */
.led-bank {
  display: flex;
  flex-direction: column;
  gap: 0.45rem;
  min-width: 0;
}

.led-row {
  display: flex;
  flex-wrap: wrap;
  gap: 0.45rem 0.7rem;
}

.led-lamp {
  display: inline-flex;
  align-items: center;
  gap: 0.3rem;
  font-size: 0.66rem;
  font-weight: 700;
  letter-spacing: 0.08em;
  color: #6b685f;
  transition: color 0.15s ease;
}

.led-dot {
  width: 7px;
  height: 7px;
  border-radius: 50%;
  background: #2f2e28;
  border: 1px solid #48463d;
  display: inline-block;
  transition: background 0.12s ease, box-shadow 0.12s ease;
}

.led-lamp.on {
  color: var(--ink);
}
.led-lamp.on.green .led-dot {
  background: var(--lime);
  box-shadow: 0 0 8px var(--lime);
}
.led-lamp.on.blue .led-dot {
  background: var(--blue);
  box-shadow: 0 0 8px var(--blue);
}
.led-lamp.on.amber .led-dot {
  background: var(--amber);
  box-shadow: 0 0 8px var(--amber);
}
.led-lamp.on.gold .led-dot {
  background: var(--amber-hot);
  box-shadow: 0 0 9px var(--amber-hot);
}
.led-lamp.on.red .led-dot {
  background: var(--needle);
  box-shadow: 0 0 10px var(--needle);
}

.smeter-wrap {
  display: flex;
  align-items: center;
  gap: 0.45rem;
  background: #0e0d0a;
  border: 1px solid #302f28;
  border-radius: 4px;
  padding: 0.3rem 0.5rem;
}

.smeter-lbl {
  font-size: 0.62rem;
  letter-spacing: 0.1em;
  color: var(--muted);
}

.smeter-bars {
  display: flex;
  gap: 3px;
  flex: 1;
  max-width: 190px;
}

.smeter-seg {
  height: 9px;
  flex: 1;
  border-radius: 1px;
  background: #22211b;
  transition: background 0.14s ease, box-shadow 0.14s ease;
}

.smeter-seg.lit.s-low {
  background: var(--lime);
  box-shadow: 0 0 5px rgba(166, 217, 106, 0.6);
}
.smeter-seg.lit.s-mid {
  background: var(--amber-hot);
  box-shadow: 0 0 6px rgba(255, 190, 46, 0.7);
}
.smeter-seg.lit.s-hi {
  background: var(--needle);
  box-shadow: 0 0 7px rgba(255, 90, 54, 0.8);
}

.smeter-val {
  font-size: 0.68rem;
  color: var(--gold);
  min-width: 54px;
  text-align: right;
}

/* Right deck buttons */
.deck-controls {
  display: flex;
  flex-direction: column;
  align-items: flex-end;
  gap: 0.35rem;
}

.deck-btn {
  font: inherit;
  font-size: 0.7rem;
  font-weight: 800;
  letter-spacing: 0.1em;
  padding: 0.35rem 0.7rem;
  border-radius: 4px;
  border: 1px solid var(--chassis-line);
  background: #282721;
  color: var(--muted);
  cursor: pointer;
}

.deck-btn.active {
  border-color: var(--amber);
  color: var(--amber-hot);
  box-shadow: inset 0 0 8px rgba(245, 158, 11, 0.2);
}

.deck-stats {
  display: flex;
  gap: 0.6rem;
  font-size: 0.66rem;
  color: var(--muted);
}

/* --- Main Dial + WoW Combat Text Stage --- */
.dial-stage {
  position: relative;
  padding-top: 96px; /* headroom above glass for floating WoW damage numbers */
}

.combat-layer {
  position: absolute;
  inset: 0 0 auto 0;
  height: 150px;
  pointer-events: none;
  overflow: visible;
  z-index: 30;
}

.combat-pop {
  position: absolute;
  bottom: 18px;
  transform: translateX(-50%);
  text-align: center;
  white-space: nowrap;
  font-family: "Avenir Next Condensed", "Arial Narrow", system-ui, sans-serif;
  animation: wowFloat 2.65s cubic-bezier(0.18, 0.89, 0.32, 1) forwards;
  will-change: transform, opacity;
}

.combat-pop.pop-crit {
  animation: wowCrit 2.85s cubic-bezier(0.16, 1, 0.3, 1) forwards;
}

.pop-main {
  font-size: 1.55rem;
  font-weight: 900;
  letter-spacing: 0.02em;
  line-height: 1;
  text-shadow:
    -2px -2px 0 #090806,
    2px -2px 0 #090806,
    -2px 2px 0 #090806,
    2px 2px 0 #090806,
    0 3px 10px rgba(0, 0, 0, 0.9);
}

.combat-pop.pop-crit .pop-main {
  font-size: 2.05rem;
}

.pop-sub {
  margin-top: 2px;
  font-family: ui-monospace, SFMono-Regular, Menlo, Consolas, monospace;
  font-size: 0.7rem;
  font-weight: 700;
  color: var(--ink);
  text-shadow:
    0 1px 2px #000,
    0 0 6px #000;
}

.pop-gold .pop-main {
  color: #ffd24c;
}
.pop-crit .pop-main {
  color: #ffbe2e;
  filter: drop-shadow(0 0 10px rgba(255, 190, 46, 0.75));
}
.pop-sync .pop-main {
  color: var(--blue);
  filter: drop-shadow(0 0 12px rgba(176, 202, 255, 0.85));
}
.pop-ack .pop-main {
  color: #ff9f1c;
}
.pop-warn .pop-main {
  color: var(--coral);
}

@keyframes wowFloat {
  0% {
    opacity: 0;
    transform: translate(-50%, 16px) scale(0.55);
  }
  12% {
    opacity: 1;
    transform: translate(calc(-50% + var(--dx) * 0.25), -14px) scale(1.22);
  }
  26% {
    opacity: 1;
    transform: translate(calc(-50% + var(--dx) * 0.5), -32px) scale(1);
  }
  78% {
    opacity: 0.95;
    transform: translate(calc(-50% + var(--dx) * 0.88), calc(-1 * var(--rise) * 0.82)) scale(0.98);
  }
  100% {
    opacity: 0;
    transform: translate(calc(-50% + var(--dx)), calc(-1 * var(--rise))) scale(0.88);
  }
}

@keyframes wowCrit {
  0% {
    opacity: 0;
    transform: translate(-50%, 20px) scale(0.4);
  }
  11% {
    opacity: 1;
    transform: translate(calc(-50% + var(--dx) * 0.2), -20px) scale(1.44);
  }
  24% {
    opacity: 1;
    transform: translate(calc(-50% + var(--dx) * 0.45), -38px) scale(1.06);
  }
  78% {
    opacity: 1;
    transform: translate(calc(-50% + var(--dx) * 0.85), calc(-1 * var(--rise) * 0.88)) scale(1.02);
  }
  100% {
    opacity: 0;
    transform: translate(calc(-50% + var(--dx)), calc(-1 * var(--rise) - 16px)) scale(0.9);
  }
}

/* Recessed 1985 backlit glass dial */
.dial-glass {
  position: relative;
  height: 138px;
  border-radius: 7px;
  background: linear-gradient(180deg, #17140d 0%, var(--dial-bg) 38%, #110f0b 100%);
  border: 2px solid #35332b;
  box-shadow:
    inset 0 6px 18px rgba(0, 0, 0, 0.92),
    inset 0 -3px 10px rgba(0, 0, 0, 0.75);
  overflow: hidden;
  transition: border-color 0.2s ease;
}

.dial-glass.rx-pulse {
  border-color: rgba(245, 158, 11, 0.75);
}

.dial-bulb-glow {
  position: absolute;
  inset: 0;
  pointer-events: none;
  background:
    radial-gradient(ellipse 68% 45% at 50% -10%, rgba(245, 158, 11, 0.22), transparent 72%),
    linear-gradient(180deg, rgba(255, 224, 150, 0.06) 0%, transparent 30%);
}

.dial-scale {
  position: absolute;
  inset: 0;
}

.scale-tick {
  position: absolute;
  top: 56px;
  width: 1px;
  height: 8px;
  background: rgba(184, 180, 170, 0.28);
  transform: translateX(-50%);
}

.scale-tick.mid {
  height: 12px;
  background: rgba(227, 207, 154, 0.45);
}

.scale-tick.major {
  height: 18px;
  width: 1.5px;
  background: rgba(227, 207, 154, 0.78);
}

.scale-num {
  position: absolute;
  top: -19px;
  left: 50%;
  transform: translateX(-50%);
  font-size: 0.7rem;
  font-weight: 700;
  color: var(--gold);
  text-shadow: 0 0 6px rgba(245, 158, 11, 0.35);
}

.dial-rail {
  position: absolute;
  left: 2%;
  right: 2%;
  top: 75px;
  height: 2px;
  background: linear-gradient(
    90deg,
    rgba(227, 207, 154, 0.2),
    rgba(245, 158, 11, 0.65),
    rgba(227, 207, 154, 0.2)
  );
}

/* Phosphor trail between hops */
.needle-trail {
  position: absolute;
  top: 72px;
  height: 8px;
  border-radius: 4px;
  background: linear-gradient(
    90deg,
    rgba(255, 90, 54, 0.18),
    rgba(245, 158, 11, 0.52),
    rgba(255, 90, 54, 0.18)
  );
  filter: blur(2px);
  pointer-events: none;
  animation: trailFade 0.65s ease-out forwards;
}

@keyframes trailFade {
  0% {
    opacity: 0.9;
  }
  100% {
    opacity: 0;
  }
}

/* Impact ring on the rail */
.impact-ring {
  position: absolute;
  top: 76px;
  width: 14px;
  height: 14px;
  border-radius: 50%;
  border: 2px solid var(--amber-hot);
  transform: translate(-50%, -50%) scale(0.4);
  pointer-events: none;
  z-index: 12;
  animation: ringBurst 0.9s ease-out forwards;
}

.impact-ring.ring-sync {
  border-color: var(--blue);
}
.impact-ring.ring-warn {
  border-color: var(--coral);
}

@keyframes ringBurst {
  0% {
    opacity: 0.95;
    transform: translate(-50%, -50%) scale(0.4);
  }
  100% {
    opacity: 0;
    transform: translate(-50%, -50%) scale(4.8);
  }
}

/* Station markers on the dial */
.station-pin {
  position: absolute;
  transform: translateX(-50%);
  display: flex;
  flex-direction: column;
  align-items: center;
  pointer-events: none;
  z-index: 8;
}

.pin-unit {
  top: 10px;
}

.pin-sync {
  top: 80px;
}

.pin-pending {
  top: 10px;
}

.pin-stem {
  width: 2px;
  height: 12px;
  background: currentColor;
  opacity: 0.7;
}

.pin-tag {
  font-size: 0.64rem;
  font-weight: 800;
  letter-spacing: 0.04em;
  padding: 0.1rem 0.38rem;
  border-radius: 3px;
  white-space: nowrap;
  border: 1px solid currentColor;
  background: rgba(12, 11, 9, 0.88);
}

.pin-unit {
  color: var(--gold);
}
.pin-unit.locked {
  color: var(--lime);
}
.pin-unit.imminent {
  color: var(--amber-hot);
}
.pin-unit.active .pin-tag {
  background: rgba(245, 158, 11, 0.22);
  box-shadow: 0 0 10px rgba(245, 158, 11, 0.45);
}

.pin-cd {
  font-style: normal;
  margin-left: 0.25rem;
  opacity: 0.85;
}

.pin-sync {
  color: rgba(176, 202, 255, 0.72);
}
.pin-sync.active {
  color: var(--blue);
}
.pin-sync.active .pin-tag {
  background: rgba(176, 202, 255, 0.16);
  box-shadow: 0 0 10px rgba(176, 202, 255, 0.45);
}

.pin-pending {
  color: var(--amber-hot);
}

/* The 1985 orange-red sliding tuner needle */
.tuner-needle {
  position: absolute;
  top: 4px;
  bottom: 4px;
  width: 4px;
  transform: translateX(-50%);
  z-index: 20;
  pointer-events: none;
  /* Slight mechanical spring overshoot like a weighted car stereo dial string */
  transition: left 0.44s cubic-bezier(0.22, 1.14, 0.36, 1);
}

.needle-cap {
  width: 10px;
  height: 7px;
  margin-left: -3px;
  border-radius: 2px 2px 0 0;
  background: #e3cf9a;
  box-shadow: 0 0 6px rgba(245, 158, 11, 0.7);
}

.needle-bar {
  width: 3px;
  height: calc(100% - 14px);
  margin: 0 auto;
  background: linear-gradient(180deg, #ff7a45 0%, var(--needle) 55%, #ff9f1c 100%);
  box-shadow:
    0 0 8px rgba(255, 90, 54, 0.95),
    0 0 18px rgba(245, 158, 11, 0.55);
}

.needle-tip {
  width: 0;
  height: 0;
  margin-left: -2px;
  border-left: 4px solid transparent;
  border-right: 4px solid transparent;
  border-top: 6px solid var(--needle);
}

/* --- 1985 Car Radio Push-Button Presets --- */
.preset-bar {
  display: grid;
  grid-template-columns: repeat(auto-fit, minmax(138px, 1fr));
  gap: 0.5rem;
  margin-top: 0.75rem;
}

.preset-key {
  position: relative;
  background: linear-gradient(180deg, #2a2923 0%, #1c1b17 100%);
  border: 1px solid var(--chassis-line);
  border-radius: 5px;
  padding: 0.48rem 0.6rem 0.52rem;
  box-shadow: inset 0 1px 0 rgba(255, 255, 255, 0.06);
  overflow: hidden;
  transition: border-color 0.18s ease, box-shadow 0.18s ease;
}

.preset-key.active {
  border-color: var(--amber);
  background: linear-gradient(180deg, #322c1e 0%, #1e1b14 100%);
  box-shadow:
    inset 0 0 12px rgba(245, 158, 11, 0.16),
    0 0 10px rgba(245, 158, 11, 0.2);
}

.preset-key.imminent:not(.active) {
  border-color: rgba(245, 158, 11, 0.55);
}

.preset-led {
  position: absolute;
  top: 0;
  left: 10%;
  right: 10%;
  height: 2px;
  background: transparent;
  transition: background 0.18s ease, box-shadow 0.18s ease;
}

.preset-key.active .preset-led {
  background: var(--amber-hot);
  box-shadow: 0 0 8px var(--amber);
}
.preset-sync.active .preset-led {
  background: var(--blue);
  box-shadow: 0 0 8px var(--blue);
}

.preset-head {
  display: flex;
  align-items: center;
  gap: 0.38rem;
  font-size: 0.76rem;
  font-weight: 800;
}

.preset-num {
  font-size: 0.62rem;
  padding: 0.05rem 0.3rem;
  border-radius: 2px;
  background: #12110e;
  border: 1px solid #3c3a32;
  color: var(--gold);
}

.preset-name {
  overflow: hidden;
  text-overflow: ellipsis;
  white-space: nowrap;
}

.preset-model {
  margin-left: auto;
  font-size: 0.62rem;
  color: var(--muted);
}

.preset-meta {
  display: flex;
  justify-content: space-between;
  gap: 0.4rem;
  margin-top: 0.28rem;
  font-size: 0.67rem;
  color: var(--muted);
}

.preset-progress {
  position: absolute;
  left: 0;
  right: 0;
  bottom: 0;
  height: 2px;
  background: rgba(255, 255, 255, 0.06);
}

.preset-progress-fill {
  height: 100%;
  background: var(--amber);
  transition: width 0.25s linear;
}

/* --- Recent RF Hits strip --- */
.hits-panel {
  margin-top: 0.9rem;
  background: var(--chassis-face);
  border: 1px solid var(--chassis-line);
  border-radius: 8px;
  padding: 0.7rem 0.85rem;
  color: var(--ink);
}

.hits-head {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: 0.6rem;
  margin-bottom: 0.5rem;
}

.hits-title {
  font-size: 0.76rem;
  font-weight: 800;
  letter-spacing: 0.08em;
  text-transform: uppercase;
  color: var(--gold);
}

.hits-warn {
  font-size: 0.72rem;
  color: var(--coral);
}

.hits-toggle {
  display: inline-flex;
  align-items: center;
  gap: 0.35rem;
  font-size: 0.72rem;
  color: var(--muted);
  cursor: pointer;
}

.hits-list {
  display: flex;
  flex-direction: column;
  gap: 0.35rem;
}

.hit-row {
  display: grid;
  grid-template-columns: auto auto 1fr auto auto;
  align-items: center;
  gap: 0.45rem 0.65rem;
  width: 100%;
  text-align: left;
  font: inherit;
  font-size: 0.76rem;
  color: var(--ink);
  background: #1a1915;
  border: 1px solid #32312a;
  border-radius: 5px;
  padding: 0.42rem 0.6rem;
  cursor: pointer;
}

.hit-row:hover {
  border-color: var(--amber);
}

.hit-badge {
  font-size: 0.62rem;
  font-weight: 800;
  letter-spacing: 0.06em;
  padding: 0.1rem 0.38rem;
  border-radius: 3px;
  background: #2b2922;
  color: var(--gold);
}

.hit-rx_data .hit-badge {
  background: rgba(166, 217, 106, 0.16);
  color: var(--lime);
}
.hit-rx_sync .hit-badge {
  background: rgba(176, 202, 255, 0.18);
  color: var(--blue);
}
.hit-tx_ack .hit-badge {
  background: rgba(245, 158, 11, 0.2);
  color: var(--amber-hot);
}
.hit-rx_unpaired .hit-badge,
.hit-rx_unknown .hit-badge {
  background: rgba(239, 140, 153, 0.18);
  color: var(--coral);
}

.hit-freq {
  color: var(--gold);
}

.hit-label {
  overflow: hidden;
  text-overflow: ellipsis;
  white-space: nowrap;
}

.hit-rssi {
  color: var(--muted);
}

.hit-age {
  color: var(--muted);
  font-size: 0.7rem;
}

.hit-details {
  grid-column: 1 / -1;
  display: flex;
  flex-wrap: wrap;
  gap: 0.45rem 0.9rem;
  padding-top: 0.35rem;
  border-top: 1px solid #2d2c25;
  font-size: 0.7rem;
  color: var(--muted);
}

.hits-empty {
  font-size: 0.78rem;
  color: var(--muted);
  padding: 0.35rem 0;
}

@media (max-width: 680px) {
  .faceplate-top {
    grid-template-columns: 1fr auto;
  }
  .led-bank {
    grid-column: 1 / -1;
    order: 3;
  }
  .vfd-freq {
    font-size: 1.55rem;
  }
  .dial-stage {
    padding-top: 84px;
  }
  .hit-row {
    grid-template-columns: auto 1fr auto;
  }
  .hit-freq,
  .hit-rssi {
    font-size: 0.7rem;
  }
}

@media (prefers-reduced-motion: reduce) {
  .tuner-needle {
    transition: none;
  }
  .combat-pop,
  .combat-pop.pop-crit {
    animation-duration: 1.5s;
  }
}
</style>
