import { useState } from 'react'
import {
  CartesianGrid,
  Line,
  LineChart,
  ReferenceArea,
  ResponsiveContainer,
  Tooltip,
  XAxis,
  YAxis,
} from 'recharts'

export interface TrendSeriesPoint {
  value: number
  at: string
}

export type TrendTone = 'primary' | 'secondary' | 'accent'

export interface TrendComfortBand {
  min: number
  max: number
}

interface TrendChartProps {
  points: TrendSeriesPoint[]
  label: string
  formatValue: (value: number) => string
  tone?: TrendTone
  height?: number
  /** Minimum y-axis span. A flat 21.0°C series stays a line instead of filling the plot. */
  minSpan?: number
  comfortBand?: TrendComfortBand | null
  comfortLabel?: string | null
}

const TONE_STROKE: Record<TrendTone, string> = {
  primary: 'var(--color-primary)',
  secondary: 'var(--color-secondary)',
  accent: 'var(--color-accent)',
}

interface ChartRow {
  index: number
  at: string
  value: number
}

function formatChartClock(iso: string, spanMs: number): string {
  const date = new Date(iso)
  if (Number.isNaN(date.getTime())) return '—'
  if (spanMs >= 18 * 60 * 60 * 1000) {
    return date.toLocaleString([], {
      month: 'short',
      day: 'numeric',
      hour: '2-digit',
      minute: '2-digit',
    })
  }
  return date.toLocaleTimeString([], {
    hour: '2-digit',
    minute: '2-digit',
  })
}

function formatChartStamp(iso: string): string {
  const date = new Date(iso)
  if (Number.isNaN(date.getTime())) return '—'
  return date.toLocaleString([], {
    month: 'short',
    day: 'numeric',
    hour: '2-digit',
    minute: '2-digit',
    second: '2-digit',
  })
}

function parseActiveIndex(value: unknown): number | null {
  if (typeof value === 'number' && Number.isInteger(value)) return value
  if (typeof value === 'string' && value !== '' && Number.isInteger(Number(value))) {
    return Number(value)
  }
  return null
}

function niceStep(rough: number): number {
  if (!(rough > 0) || !Number.isFinite(rough)) return 1
  const pow = 10 ** Math.floor(Math.log10(rough))
  const fraction = rough / pow
  const nice = fraction <= 1 ? 1 : fraction <= 2 ? 2 : fraction <= 5 ? 5 : 10
  return nice * pow
}

function snap(value: number, step: number): number {
  return Math.round(Math.round(value / step) * step * 1e6) / 1e6
}

function chartYDomain(
  values: number[],
  minSpan: number,
): { domain: [number, number]; step: number } {
  const min = Math.min(...values)
  const max = Math.max(...values)
  const span = Math.max(max - min, minSpan)
  const mid = (min + max) / 2
  const step = niceStep(span / 4)
  let low = snap(Math.floor((mid - span / 2) / step) * step, step)
  let high = snap(Math.ceil((mid + span / 2) / step) * step, step)
  if (high <= low) high = snap(low + step, step)
  if (min <= low + step * 0.15) low = snap(low - step, step)
  if (max >= high - step * 0.15) high = snap(high + step, step)
  return { domain: [low, high], step }
}

function yTicks(low: number, high: number, step: number): number[] {
  const count = Math.round((high - low) / step)
  if (count <= 0 || count > 8) return [low, high]
  return Array.from({ length: count + 1 }, (_, index) => snap(low + index * step, step))
}

function xTickIndexes(count: number): number[] {
  const maxTicks = 4
  if (count <= maxTicks) return Array.from({ length: count }, (_, index) => index)
  const slots = maxTicks - 1
  const indexes = new Set<number>()
  for (let i = 0; i < maxTicks; i++) indexes.add(Math.round((i * (count - 1)) / slots))
  return [...indexes].sort((a, b) => a - b)
}

function bandIsVisible(band: TrendComfortBand, domain: [number, number]): boolean {
  const [low, high] = domain
  if (!(band.max > low && band.min < high)) return false
  return !(band.min <= low && band.max >= high)
}

export function TrendChart({
  points,
  label,
  formatValue,
  tone = 'primary',
  height = 240,
  minSpan,
  comfortBand = null,
  comfortLabel = null,
}: TrendChartProps) {
  const [hoverIndex, setHoverIndex] = useState<number | null>(null)

  if (points.length < 2) {
    return (
      <div
        className="text-base-content/50 flex flex-col items-center justify-center gap-1 px-4 text-center text-sm"
        style={{ height }}
      >
        <span>Need more readings from this sensor to chart a trend.</span>
        <span className="text-xs opacity-70">At least two points in the last 24 hours.</span>
      </div>
    )
  }

  const stroke = TONE_STROKE[tone]
  const data: ChartRow[] = points.map((point, index) => ({
    index,
    at: point.at,
    value: point.value,
  }))

  const showAllDots = data.length <= 24
  const values = data.map((row) => row.value)
  const minValue = Math.min(...values)
  const maxValue = Math.max(...values)
  const span = maxValue - minValue
  const effectiveMinSpan =
    minSpan ?? Math.max(span, Math.abs(maxValue) * 0.2, Math.abs(minValue) * 0.2, 1)
  const { domain: yDomain, step } = chartYDomain(values, effectiveMinSpan)
  const xTicks = xTickIndexes(data.length)
  const spanMs = new Date(data[data.length - 1]!.at).getTime() - new Date(data[0]!.at).getTime()
  const showBand = comfortBand != null && bandIsVisible(comfortBand, yDomain)
  const activeRow =
    hoverIndex != null && hoverIndex >= 0 && hoverIndex < data.length ? data[hoverIndex] : null

  return (
    <div className="w-full">
      <div className="w-full" style={{ height }} role="img" aria-label={label}>
        <ResponsiveContainer width="100%" height="100%">
          <LineChart
            data={data}
            margin={{ top: 12, right: 12, left: 4, bottom: 8 }}
            onMouseMove={(state) => {
              const next =
                parseActiveIndex(state?.activeTooltipIndex) ??
                parseActiveIndex(state?.activeIndex)
              setHoverIndex(next)
            }}
            onMouseLeave={() => setHoverIndex(null)}
          >
            <CartesianGrid
              stroke="var(--color-base-300)"
              strokeDasharray="3 3"
              vertical={false}
            />
            {showBand && comfortBand && (
              <ReferenceArea
                y1={Math.max(comfortBand.min, yDomain[0])}
                y2={Math.min(comfortBand.max, yDomain[1])}
                fill="var(--color-success)"
                fillOpacity={0.16}
                strokeOpacity={0}
                ifOverflow="hidden"
              />
            )}
            <XAxis
              dataKey="index"
              type="number"
              domain={[0, Math.max(data.length - 1, 1)]}
              ticks={xTicks}
              interval={0}
              allowDecimals={false}
              tickFormatter={(index: number | string) => {
                const row = data[Number(index)]
                return row ? formatChartClock(row.at, spanMs) : ''
              }}
              tick={{ fill: 'var(--color-base-content)', fillOpacity: 0.45, fontSize: 11 }}
              axisLine={false}
              tickLine={false}
            />
            <YAxis
              domain={yDomain}
              ticks={yTicks(yDomain[0], yDomain[1], step)}
              tickFormatter={(value: number) => formatValue(value)}
              width={56}
              tick={{ fill: 'var(--color-base-content)', fillOpacity: 0.45, fontSize: 11 }}
              axisLine={false}
              tickLine={false}
            />
            <Tooltip
              cursor={{ stroke, strokeOpacity: 0.4, strokeWidth: 1 }}
              wrapperStyle={{ outline: 'none' }}
              content={() => {
                if (!activeRow) return null
                return (
                  <div className="border-base-300 bg-base-100 rounded-field border px-3 py-2 shadow-lg">
                    <p className="text-base-content/50 font-mono text-[10px] tracking-wide uppercase">
                      {formatChartStamp(activeRow.at)}
                    </p>
                    <p className="metric-value mt-1 text-lg">{formatValue(activeRow.value)}</p>
                  </div>
                )
              }}
            />
            <Line
              type="monotone"
              dataKey="value"
              name={label}
              stroke={stroke}
              strokeWidth={2.25}
              isAnimationActive={false}
              activeDot={{
                r: 6,
                strokeWidth: 2,
                stroke: 'var(--color-base-100)',
                fill: stroke,
              }}
              dot={showAllDots ? { r: 3.5, fill: stroke, strokeWidth: 0 } : false}
            />
          </LineChart>
        </ResponsiveContainer>
      </div>
      {showBand && comfortLabel && (
        <p className="text-base-content/50 mt-2 flex items-center gap-2 text-xs">
          <span className="bg-success/40 inline-block h-2.5 w-4 rounded-sm" aria-hidden />
          {comfortLabel}
        </p>
      )}
    </div>
  )
}
