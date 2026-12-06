import { useCallback, useEffect, useRef, useState } from 'react'
import { previewApi, throughputHistory } from './demo'
import type { Sample, Snapshot } from '../shared/console'

export const preview = document.documentElement.hasAttribute('data-window-preview')
export const api = preview ? previewApi() : window.diskConsole
export type History = (Sample | null)[]
type View = { data: Snapshot | null; history: History; message: string }

function accept(previous: View, data: Snapshot): View {
  const current = { read: data.server.readRate, write: data.server.writeRate }
  if (preview) return { data, history: throughputHistory, message: '' }
  const last = previous.data
  if (!last || last.instance !== data.instance || data.second < last.second)
    return { data, history: [current], message: '' }
  const elapsed = data.second - last.second
  if (!elapsed) return { data, history: previous.history, message: '' }
  const gaps = Array<null>(Math.min(600, elapsed - 1)).fill(null)
  return { data, history: [...previous.history, ...gaps, current].slice(-601), message: '' }
}

export function useConsole() {
  const [view, setView] = useState<View>({ data: null, history: [], message: '正在连接本机服务端' })
  const sequence = useRef(0)
  const reading = useRef(false)
  const refresh = useCallback(async (force = false) => {
    if (!force && reading.current) return
    const id = ++sequence.current
    reading.current = true
    try {
      if (!api) throw new Error('控制台接口未加载，请通过 Electron 启动')
      const result = await api.snapshot()
      if (!result.ok) throw new Error(result.message)
      if (sequence.current === id) setView(last => accept(last, result.value))
    } catch (error) {
      if (sequence.current === id) setView({ data: null, history: [], message: error instanceof Error ? error.message : String(error) })
    } finally { if (sequence.current === id) reading.current = false }
  }, [])
  useEffect(() => {
    void refresh(true)
    const timer = preview ? undefined : window.setInterval(() => void refresh(), 1000)
    return () => { window.clearInterval(timer); ++sequence.current; reading.current = false }
  }, [refresh])
  return { ...view, refresh }
}
