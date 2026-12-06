import { useState } from 'react'
import type { FormEvent } from 'react'
import type { LaunchSettings } from '../shared/console'
import { api } from './useConsole'

export function StartServer({ initial, message, refresh }: {
  initial: LaunchSettings; message: string; refresh: (force: boolean) => Promise<void>
}) {
  const [ip, setIp] = useState(initial.ip)
  const [port, setPort] = useState(String(initial.port))
  const [source, setSource] = useState(initial.source)
  const [writeback, setWriteback] = useState(initial.writeback)
  const [cache, setCache] = useState(String(initial.cacheMiB))
  const [busy, setBusy] = useState(false)
  const [error, setError] = useState('')
  async function start(event: FormEvent) {
    event.preventDefault()
    if (busy || !api) return
    setBusy(true)
    setError('')
    try {
      const result = await api.start({ ip: ip.trim(), port: Number(port), source, writeback, cacheMiB: cache === '' ? 256 : Number(cache) })
      if (!result.ok) throw new Error(result.message)
      await refresh(true)
    } catch (e) { setError(e instanceof Error ? e.message : String(e)) }
    finally { setBusy(false) }
  }
  return <form className="start-server" onSubmit={start}>
    <h2>启动服务端</h2>
    <p className="subtle" role="status">{busy ? '正在等待后台服务就绪' : message}</p>
    <div className="start-fields">
      <label className="field">监听 IP<input required value={ip} onChange={e => setIp(e.target.value)} /></label>
      <label className="field">端口<input required type="number" min="1" max="65535" value={port} onChange={e => setPort(e.target.value)} /></label>
      <label className="field">共享盘<input required pattern="[A-Za-z]:?" value={source} onChange={e => setSource(e.target.value)} /></label>
      <label className="field">回写盘<input required pattern="[A-Za-z]:?" value={writeback} onChange={e => setWriteback(e.target.value)} /></label>
      <label className="field">服务端缓存 MiB<input type="number" min="0" placeholder="256" value={cache} onChange={e => setCache(e.target.value)} /></label>
    </div>
    {error && error !== message && <p role="alert" className="field-error">{error}</p>}
    <button type="submit" disabled={busy || !api} className="button button--primary">{busy ? '正在启动' : '启动服务端'}</button>
  </form>
}
