import { useEffect, useState } from 'react'
import type { FormEvent } from 'react'
import { defaultCenter } from '../shared/console'
import type { Endpoint, GameRelease, GameState, GameUpdate, Result, Snapshot } from '../shared/console'
import { api } from './useConsole'

function valueOf<T>(result: Result<T>) {
  if (!result.ok) throw new Error(result.message)
  return result.value
}

function useGames(active: boolean) {
  const [games, setGames] = useState<GameRelease[]>([])
  const [error, setError] = useState('')
  async function reload() {
    if (api) setGames(valueOf(await api.centerGames()))
  }
  useEffect(() => {
    if (!active || !api) return
    let mounted = true
    const refresh = async () => {
      try {
        const list = valueOf(await api!.centerGames())
        if (mounted) { setGames(list); setError('') }
      } catch (reason) { if (mounted) setError(String(reason)) }
    }
    void refresh()
    const timer = window.setInterval(refresh, 3000)
    return () => { mounted = false; window.clearInterval(timer) }
  }, [active])
  return { games, error, reload }
}

export function CenterPage({ visible, onStatus }: { visible: boolean; onStatus: (online: boolean) => void }) {
  const [endpoint, setEndpoint] = useState<Endpoint>(defaultCenter)
  const [status, setStatus] = useState<boolean>()
  const [filter, setFilter] = useState('')
  const [selected, setSelected] = useState('')
  const [id, setId] = useState('')
  const [version, setVersion] = useState('')
  const [directory, setDirectory] = useState('')
  const [busy, setBusy] = useState<'start' | 'stop' | 'publish' | 'choose'>()
  const [message, setMessage] = useState('')
  const [error, setError] = useState('')
  const { games, error: listError, reload } = useGames(visible)
  const game = games.find(item => item.id === selected)
  const choices = games.filter(item => item.id === selected ||
    (item.directory + ' ' + item.id).toLowerCase().includes(filter.trim().toLowerCase()))
  const changingState = busy === 'start' || busy === 'stop'

  useEffect(() => {
    if (status !== undefined) onStatus(status)
  }, [status, onStatus])

  useEffect(() => {
    if (!api || changingState) return
    let mounted = true
    let failures = 0
    let timer: number
    const refresh = async () => {
      const ready = await api!.centerStatus(endpoint).then(result => result.ok && result.value, () => false)
      if (!mounted) return
      failures = ready ? 0 : failures + 1
      if (ready || failures >= 3) setStatus(ready)
      else setStatus(previous => previous ?? false)
      timer = window.setTimeout(refresh, 2000)
    }
    void refresh()
    return () => { mounted = false; window.clearInterval(timer) }
  }, [endpoint, changingState])

  async function start(event: FormEvent) {
    event.preventDefault()
    if (!api || busy) return
    setBusy('start'); setError('')
    try { valueOf(await api.centerStart(endpoint)); setStatus(true) }
    catch (reason) { setError(reason instanceof Error ? reason.message : String(reason)) }
    finally { setBusy(undefined) }
  }

  async function stop() {
    if (!api || busy) return
    setBusy('stop'); setError(''); setMessage('')
    try {
      valueOf(await api.centerStop(endpoint))
      setStatus(false)
    } catch (reason) { setError(reason instanceof Error ? reason.message : String(reason)) }
    finally { setBusy(undefined) }
  }

  async function choose() {
    if (!api || busy) return
    setBusy('choose'); setError('')
    try { const folder = valueOf(await api.chooseGameFolder(selected === '+')); if (folder) setDirectory(folder) }
    catch (reason) { setError(reason instanceof Error ? reason.message : String(reason)) }
    finally { setBusy(undefined) }
  }

  async function publish(event: FormEvent) {
    event.preventDefault()
    if (!api || busy || !directory || (!game && selected !== '+')) return
    setBusy('publish'); setMessage(''); setError('')
    try {
      const gameId = game?.id ?? id.trim()
      const release = version.trim()
      valueOf(await api.centerPublish({ endpoint, id: gameId, version: release, directory, isNew: selected === '+' }))
      setSelected(gameId); setId(''); setVersion(''); setDirectory('')
      setMessage(gameId + ' ' + release + ' 已发布')
      await reload()
    } catch (reason) { setError(reason instanceof Error ? reason.message : String(reason)) }
    finally { setBusy(undefined) }
  }

  return <section className="center-page" hidden={!visible} aria-label="中心服务">
    {!status && <form className="start-server" onSubmit={start}>
      <h2>启动中心服务</h2>
      <p className="subtle">{busy === 'start' ? '正在启动' : status === undefined ? '正在检查本机中心服务' : '本机中心服务未运行'}</p>
      <fieldset className="start-fields" disabled={!!busy}>
        <label className="field">监听 IP<input required value={endpoint.ip} onChange={e => setEndpoint({ ...endpoint, ip: e.target.value.trim() })} /></label>
        <label className="field">端口<input required type="number" min="1" max="65535" value={endpoint.port || ''} onChange={e => setEndpoint({ ...endpoint, port: Number(e.target.value) })} /></label>
      </fieldset>
      <button className="button button--primary" disabled={!!busy}>启动中心服务</button>
    </form>}
    {status && <>
      <div className="page-tools"><div className="page-context">
        <span className="server-state"><i />中心服务运行中</span><span>{endpoint.ip} · {endpoint.port}</span>
      </div><button type="button" className="button button--compact" disabled={!!busy} onClick={stop}>
        {busy === 'stop' ? '正在停止' : '停止中心服务'}
      </button></div>
      <form className="release-form" onSubmit={publish}>
        <h2>发布游戏版本</h2>
        <fieldset disabled={!!busy}>
          {games.length > 0 && <label className="field">搜索游戏<input value={filter} onChange={e => setFilter(e.target.value)} placeholder="目录名或游戏 ID" /></label>}
          <label className="field">游戏资源<select required value={selected} onChange={e => {
            setSelected(e.target.value); setVersion(''); setDirectory(''); setMessage(''); setError('')
          }}>
            <option value="" disabled>选择游戏资源</option>
            {choices.map(item => <option key={item.id} value={item.id}>{item.directory} · {item.id} · {item.version}</option>)}
            <option value="+">新增游戏</option>
          </select></label>
          {game && <p className="release-target">目标目录 <strong>{game.directory}</strong>　最新版本 <strong>{game.version}</strong></p>}
          {selected === '+' && <label className="field">游戏 ID<input required value={id} maxLength={64} onChange={e => setId(e.target.value)} /></label>}
          {selected && <>
            <label className="field">版本号<input required value={version} maxLength={64} onChange={e => setVersion(e.target.value)} /></label>
            <div className="field">源目录<div className="folder-field">
              <button type="button" className="button" onClick={choose}>选择文件夹</button>
              <span>{directory || (selected === '+' ? '选择 D:\\ksource_test 下的直接子目录' : '选择新版的解压目录')}</span>
            </div></div>
            <button type="submit" className="button button--primary" disabled={!directory}>{busy === 'publish' ? '正在发布' : '发布版本'}</button>
          </>}
        </fieldset>
      </form>
    </>}
    {busy === 'publish' && <p className="release-target" role="status">正在复制并生成版本清单</p>}
    {message && <p className="release-target" role="status">{message}</p>}
    {(error || listError) && <p className="field-error" role="alert">{error || listError}</p>}
  </section>
}

function formatMiB(bytes: number) { return (bytes / 1024 ** 2).toFixed(1) + ' MiB' }

export function GameUpdatePanel({ snapshot, visible }: { snapshot: Snapshot; visible: boolean }) {
  const [id, setId] = useState('')
  const [status, setStatus] = useState<GameState>({})
  const [result, setResult] = useState<GameUpdate>()
  const [busy, setBusy] = useState(false)
  const [error, setError] = useState('')
  const { games, error: listError } = useGames(visible)
  const game = games.find(item => item.id === id.trim())
  const center = snapshot.settings.center
  const instance = snapshot.instance
  useEffect(() => {
    setStatus({})
    if (!api || !id.trim() || !center || !visible) return
    let mounted = true
    const refresh = () => api!.gameState({ instance, id: id.trim() })
      .then(response => { if (mounted && response.ok) setStatus(response.value) }, () => {})
    void refresh()
    const timer = window.setInterval(refresh, 2000)
    return () => { mounted = false; window.clearInterval(timer) }
  }, [id, instance, visible, center?.ip, center?.port, result])
  async function update(event: FormEvent) {
    event.preventDefault()
    if (!api || busy) return
    setBusy(true); setError(''); setResult(undefined)
    try { setResult(valueOf(await api.gameUpdate({ instance, id: id.trim() }))) }
    catch (reason) { setError(reason instanceof Error ? reason.message : String(reason)) }
    finally { setBusy(false) }
  }
  return <section className="game-update" hidden={!visible} aria-label="游戏盘更新">
    <div className="section-head"><h2>游戏盘更新</h2><span className="subtle">{snapshot.settings.game}</span></div>
    {center ? <>
      <form className="game-update-form" onSubmit={update}>
        <label className="field">游戏 ID<input list="available-games" required value={id} disabled={busy} onChange={e => {
          setId(e.target.value); setResult(undefined); setError('')
        }} /></label>
        <datalist id="available-games">{games.map(item => <option key={item.id} value={item.id}>{item.directory}</option>)}</datalist>
        <button className="button button--primary" disabled={busy}>{busy ? '更新中' : '更新游戏'}</button>
      </form>
      {id && <p className="release-target">中心最新 <strong>{game?.version ?? '未知'}</strong>　游戏盘已应用 <strong>{result?.version ?? status.applied ?? '暂无记录'}</strong>
        {status.pending && <>　待完成 <strong>{status.pending}</strong></>}
      </p>}
      {result && <p className="release-target" role="status">更新完成　复用 {formatMiB(result.reused)}　下载 {formatMiB(result.downloaded)}</p>}
      {(error || listError) && <p className="field-error" role="alert">{error || listError}</p>}
    </> : <p className="subtle">启动服务端时可配置游戏更新中心</p>}
  </section>
}
