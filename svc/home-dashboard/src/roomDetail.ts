import type { EnvironmentReading, EnvironmentTrendPoint, OccupancyEvent } from './api/types'

const HISTORY_HOURS = 24

/** UTC ISO lower bound for the default room-detail history window. */
export function historyWindowFrom(now: Date = new Date()): string {
  return new Date(now.getTime() - HISTORY_HOURS * 60 * 60 * 1000).toISOString()
}

export interface SparklinePoint {
  x: number
  y: number
  value: number
}

/** Map a numeric series (oldest→newest) into SVG polyline coordinates. */
export function mapSparklinePoints(
  values: number[],
  width: number,
  height: number,
  padding = 4,
): SparklinePoint[] {
  if (values.length === 0) {
    return []
  }

  const min = Math.min(...values)
  const max = Math.max(...values)
  const span = max - min || 1
  const innerWidth = Math.max(width - padding * 2, 1)
  const innerHeight = Math.max(height - padding * 2, 1)

  return values.map((value, index) => {
    const x =
      values.length === 1
        ? padding + innerWidth / 2
        : padding + (index / (values.length - 1)) * innerWidth
    const y = padding + (1 - (value - min) / span) * innerHeight
    return { x, y, value }
  })
}

/** Newest-first API readings → oldest→newest temperature values (nulls dropped). */
export function temperaturesForSparkline(readings: EnvironmentReading[]): number[] {
  return metricSeries(readings, 'temperature').map((point) => point.value)
}

/** Newest-first API readings → oldest→newest humidity values (nulls dropped). */
export function humiditiesForSparkline(readings: EnvironmentReading[]): number[] {
  return metricSeries(readings, 'humidity').map((point) => point.value)
}

export type MetricKey = 'temperature' | 'humidity' | 'co2'

export interface MetricSeriesPoint {
  value: number
  at: string
  sensorId: string | null
}

/**
 * Keep history on one sensor so the chart is a real time series.
 * Do not fall back to mixing every sensor in the room — that looks like a
 * trend but is usually just one snapshot per device at nearly the same time.
 */
export function preferSensorHistory(
  readings: EnvironmentReading[],
  sensorId: string | null | undefined,
): EnvironmentReading[] {
  if (!sensorId) return readings
  return readings.filter((reading) => reading.sensorId === sensorId)
}

/** Newest-first API readings → oldest→newest metric points (nulls dropped). */
export function metricSeries(
  readings: EnvironmentReading[],
  metric: MetricKey,
): MetricSeriesPoint[] {
  return [...readings]
    .reverse()
    .map((reading) => {
      const value = reading[metric]
      if (value == null || Number.isNaN(value)) return null
      return {
        value,
        at: reading.observedAt,
        sensorId: reading.sensorId,
      }
    })
    .filter((point): point is MetricSeriesPoint => point != null)
}

/** Oldest-first trend buckets → chart points. Nulls for that metric are dropped. */
export function trendSeries(
  points: EnvironmentTrendPoint[],
  metric: MetricKey,
): MetricSeriesPoint[] {
  return points.flatMap((point) => {
    const value = point[metric]
    if (value == null || Number.isNaN(value)) return []
    return [{ value, at: point.observedAt, sensorId: null }]
  })
}

/** Short label for the span the chart actually covers. */
export function trendSpanLabel(points: { at: string }[]): string {
  if (points.length === 0) return '24h'
  const start = new Date(points[0]!.at).getTime()
  const end = new Date(points[points.length - 1]!.at).getTime()
  if (!Number.isFinite(start) || !Number.isFinite(end) || end < start) return '24h'
  const minutes = Math.round((end - start) / 60_000)
  if (minutes >= 20 * 60) return '24h'
  if (minutes < 60) return `${Math.max(minutes, 1)} min`
  const hours = Math.round(minutes / 60)
  return `${hours} h`
}

export function seriesStats(points: MetricSeriesPoint[]): {
  min: number
  max: number
  latest: number
} | null {
  if (points.length === 0) return null
  const values = points.map((point) => point.value)
  return {
    min: Math.min(...values),
    max: Math.max(...values),
    latest: values[values.length - 1]!,
  }
}

function formatReadingWindow(fromIso: string, toIso: string): string | null {
  const start = new Date(fromIso).getTime()
  const end = new Date(toIso).getTime()
  if (!Number.isFinite(start) || !Number.isFinite(end) || end < start) return null
  const ms = end - start
  if (ms < 45_000) return 'the last minute'
  const minutes = Math.round(ms / 60_000)
  if (minutes < 60) return `the last ${minutes} min`
  const hours = Math.round(minutes / 60)
  if (hours < 36) return `the last ${hours} h`
  return 'the last day'
}

/** One line for the trend chart: steady, a net rise/fall, or a wiggle that ended flat. */
export function trendCaption(
  points: MetricSeriesPoint[],
  formatDelta: (value: number) => string,
  steadyWithin: number,
): string | null {
  if (points.length < 2) return null
  const first = points[0]!
  const last = points[points.length - 1]!
  const values = points.map((point) => point.value)
  const min = Math.min(...values)
  const max = Math.max(...values)
  const across = formatReadingWindow(first.at, last.at)
  const window = across ? ` across ${across}` : ''
  if (max - min < steadyWithin) return `Steady${window}`
  const delta = last.value - first.value
  if (Math.abs(delta) < steadyWithin) {
    return `Varied by ${formatDelta(max - min)}${window}`
  }
  const direction = delta > 0 ? 'Up' : 'Down'
  return `${direction} ${formatDelta(Math.abs(delta))}${window}`
}

/** Newest-first readings → first (latest) reading per sensorId. */
export function latestReadingPerSensor(
  readings: EnvironmentReading[],
  sensorIds?: Set<string>,
): EnvironmentReading[] {
  const bySensor = new Map<string, EnvironmentReading>()
  for (const reading of readings) {
    if (!reading.sensorId) continue
    if (sensorIds && !sensorIds.has(reading.sensorId)) continue
    if (bySensor.has(reading.sensorId)) continue
    bySensor.set(reading.sensorId, reading)
  }
  return [...bySensor.values()]
}

/** Most recent reading that has a numeric value for the metric. */
export function latestMetricReading(
  readings: EnvironmentReading[],
  metric: MetricKey,
): EnvironmentReading | null {
  const ranked = [...readings].sort(
    (a, b) => new Date(b.observedAt).getTime() - new Date(a.observedAt).getTime(),
  )
  return (
    ranked.find((reading) => {
      const value = reading[metric]
      return value != null && !Number.isNaN(value)
    }) ?? null
  )
}

/** Most recent reading that carries a light level. */
export function latestLightReading(
  readings: EnvironmentReading[],
): EnvironmentReading | null {
  const ranked = [...readings].sort(
    (a, b) => new Date(b.observedAt).getTime() - new Date(a.observedAt).getTime(),
  )
  return ranked.find((reading) => Boolean(reading.lightLevel?.trim())) ?? null
}

/** Synthetic "now" reading for room overview comfort / tiles (latest per field). */
export function overviewReading(
  latestBySensor: EnvironmentReading[],
): EnvironmentReading | null {
  if (latestBySensor.length === 0) return null
  const temp = latestMetricReading(latestBySensor, 'temperature')
  const humidity = latestMetricReading(latestBySensor, 'humidity')
  const co2 = latestMetricReading(latestBySensor, 'co2')
  const light = latestLightReading(latestBySensor)
  const base = temp ?? humidity ?? co2 ?? light ?? latestBySensor[0]!
  return {
    ...base,
    sensorId: null,
    sensorType: light?.sensorType ?? base.sensorType,
    temperature: temp?.temperature ?? null,
    humidity: humidity?.humidity ?? null,
    co2: co2?.co2 ?? null,
    light: light?.light ?? null,
    lightLevel: light?.lightLevel ?? null,
    observedAt: base.observedAt,
  }
}

export function formatConditionTemp(temperature: number | null | undefined): string | null {
  if (temperature == null || Number.isNaN(temperature)) {
    return null
  }
  return `${temperature.toFixed(1)}°C`
}

export function formatConditionHumidity(humidity: number | null | undefined): string | null {
  if (humidity == null || Number.isNaN(humidity)) {
    return null
  }
  return `${Math.round(humidity)}%`
}

export function formatConditionCo2(co2: number | null | undefined): string | null {
  if (co2 == null || Number.isNaN(co2)) {
    return null
  }
  return `${Math.round(co2)} ppm`
}

export function formatEventTime(iso: string, options: { withSeconds?: boolean } = {}): string {
  const date = new Date(iso)
  if (Number.isNaN(date.getTime())) {
    return iso
  }
  return date.toLocaleString([], {
    month: 'short',
    day: 'numeric',
    hour: '2-digit',
    minute: '2-digit',
    ...(options.withSeconds ? { second: '2-digit' as const } : {}),
  })
}

/** Newest-first occupancy list → latest event per sensorId. */
export function latestOccupancyBySensor(
  events: OccupancyEvent[],
): Record<string, OccupancyEvent> {
  const bySensor: Record<string, OccupancyEvent> = {}
  for (const event of events) {
    if (!event.sensorId || bySensor[event.sensorId]) continue
    bySensor[event.sensorId] = event
  }
  return bySensor
}

export function formatOccupancyState(event: OccupancyEvent): string {
  if (event.eventType === 'PRESENCE') {
    if (event.present == null) return 'Unknown'
    return event.present ? 'Present' : 'Clear'
  }
  if (event.open == null) return 'Unknown'
  return event.open ? 'Open' : 'Closed'
}

export function formatOccupancySummary(
  event: OccupancyEvent,
  sensorNames?: Record<string, string>,
): string {
  const sensorLabel =
    (event.sensorId && sensorNames?.[event.sensorId]) || event.sensorId || null

  let action: string
  if (event.eventType === 'PRESENCE') {
    if (event.present == null) {
      action = 'Presence update'
    } else {
      action = event.present ? 'Someone present' : 'Room clear'
    }
  } else if (event.open == null) {
    action = 'Opening update'
  } else {
    action = event.open ? 'Opened' : 'Closed'
  }

  return sensorLabel ? `${action} · ${sensorLabel}` : action
}

export function pointsToPolyline(points: SparklinePoint[]): string {
  return points.map((point) => `${point.x.toFixed(2)},${point.y.toFixed(2)}`).join(' ')
}
