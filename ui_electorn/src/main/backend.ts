import { execFile, spawn } from 'node:child_process'
import { access, open, readFile, readdir } from 'node:fs/promises'
import { isIPv4 } from 'node:net'
import { isAbsolute, join } from 'node:path'
import { promisify } from 'node:util'
import type { Catalog, Client, Command, LaunchSettings, Point, Snapshot } from '../shared/console'
import { defaultSettings, unreadableServer } from '../shared/console'
import { centerGames, readRecord, releaseId, validateEndpoint } from './center'

const exec = promisify(execFile)
const pipeDirectory = '\\\\.\\pipe\\'
const prefix = 'SharedDiskTest.Console.'
const option = (name: string) => process.argv.find(s => s.startsWith('--' + name + '='))?.slice(name.length + 3)
let target = option('server')
const mib = 1024 * 1024

async function locatePipe() {
  if (target) {
    const [ip, portText, extra] = target.split(':')
    const port = Number(portText)
    if (!isIPv4(ip) || extra !== undefined || !/^\d{1,5}$/.test(portText) || port < 1 || port > 65535)
      throw new Error('--server 需要 IPv4 监听地址和端口')
    return { name: prefix + ip + '.' + port, ip, port }
  }
  const entries = await readdir(pipeDirectory)
  const direct = entries.filter(name => name.startsWith(prefix))
  // 枚举可能返回带容器前缀的名字，打开时始终只用当前进程可见的本机管道名。
  const names = direct.length ? direct : [...new Set(entries.map(name => name.slice(name.lastIndexOf('\\') + 1))
    .filter(name => name.startsWith(prefix)))]
  const endpoints = names.flatMap(name => {
    const address = name.slice(prefix.length)
    const split = address.lastIndexOf('.')
    const ip = address.slice(0, split), port = Number(address.slice(split + 1))
    return isIPv4(ip) && Number.isInteger(port) && port > 0 && port <= 65535 ? [{ name, ip, port }] : []
  })
  if (!endpoints.length) throw new Error('本机服务端尚未启动')
  if (endpoints.length > 1) throw new Error('发现多个服务端，请用 --server=监听IP:端口 指定实例')
  return endpoints[0]
}

async function readPipe(name: string): Promise<string> {
  // 只读句柄让普通权限的界面也能连接同一用户提升权限运行的服务端。
  const handle = await open(pipeDirectory + name, 'r')
  const chunks: Buffer[] = []
  let size = 0
  try {
    while (size < 16 * 1024 * 1024) {
      const buffer = Buffer.allocUnsafe(65536)
      const { bytesRead } = await handle.read(buffer, 0, buffer.length, null)
      if (!bytesRead) throw new Error('服务端连接已关闭')
      const chunk = buffer.subarray(0, bytesRead)
      const end = chunk.indexOf(10)
      chunks.push(end < 0 ? chunk : chunk.subarray(0, end))
      if (end >= 0) return Buffer.concat(chunks).toString('utf8')
      size += bytesRead
    }
    throw new Error('服务端快照过大')
  } finally { await handle.close() }
}

function duration(ms: number) {
  const sec = Math.max(0, Math.floor(ms / 1000))
  if (sec >= 3600) return Math.floor(sec / 3600) + ' 小时 ' + Math.floor(sec % 3600 / 60) + ' 分'
  return Math.floor(sec / 60) + ' 分 ' + sec % 60 + ' 秒'
}

function pointId(value: unknown): number {
  if (value === null) return 0
  if (typeof value !== 'number' || !Number.isInteger(value) || value <= 0 || value > 0xffffffff)
    throw new Error('还原点编号无效')
  return value
}

async function readCatalog(drive: string, volume?: string): Promise<Catalog> {
  const base: Catalog = { points: [{ id: 0, name: '基础盘', parentId: null }], currentId: 0, pending: null, superIp: '' }
  let content: string
  try { content = await readFile(join(drive + '\\', 'kimage_test', 'restore_points.json'), 'utf8') }
  catch (error) { if ((error as NodeJS.ErrnoException).code === 'ENOENT') return base; throw error }
  const data = JSON.parse(content)
  base.superIp = data.superIp ?? ''
  if (data.publishingName) throw new Error('服务端正在发布或恢复还原点')
  if (volume && data.volume && data.volume !== volume) throw new Error('还原点目录属于其他共享卷')
  const known = new Set([0])
  for (const item of data.points) {
    const id = pointId(item.id), parentId = pointId(item.parentId)
    if (!id || known.has(id) || !known.has(parentId) || typeof item.name !== 'string')
      throw new Error('还原点目录中的父子关系无效')
    known.add(id)
    base.points.push({ id, parentId, name: item.name })
  }
  base.currentId = pointId(data.currentPointId)
  if (!known.has(base.currentId)) throw new Error('当前还原点不存在')
  if (data.pending) {
    const parentId = pointId(data.pending.parentId)
    if (!isIPv4(data.pending.ip) || data.pending.volume !== (volume || data.volume) || !known.has(parentId))
      throw new Error('临时回写记录无效')
    base.pending = { ip: data.pending.ip, parentId }
  }
  return base
}

type Traffic = {
  readBps: number; writeBps: number; readIops: number; writeIops: number; inFlight: number
  queued: number; readBytes: number; writeBytes: number
}
type Connection = Omit<Client, 'readRate' | 'writeRate' | 'duration'> & Traffic & { attachedAtMs: number }
function rates(t: Traffic) {
  return { readRate: t.readBps / mib, writeRate: t.writeBps / mib, readIops: t.readIops,
    writeIops: t.writeIops, inFlight: t.inFlight, queued: t.queued }
}

async function readSnapshot(endpoint?: { name: string; ip: string; port: number }) {
  endpoint ??= await locatePipe()
  const w = JSON.parse(await readPipe(endpoint.name))
  const legacyDual = w.exportName === 'image' && !w.imageDrive && !w.gameDrive
  const source = w.imageDrive || (typeof w.exportName === 'string' && /^[A-Z]$/.test(w.exportName) ? w.exportName + ':' : '')
  const game = w.gameDrive || undefined
  const dual = w.exportName === 'image' && (legacyDual || /^[A-Z]:$/.test(game ?? ''))
  if (w.version !== 1 || w.ip !== endpoint.ip || w.port !== endpoint.port ||
      typeof w.writeback !== 'string' || !/^[A-Z]:$/.test(w.writeback) || (!legacyDual && !/^[A-Z]:$/.test(source)) ||
      (!dual && !/^[A-Z]$/.test(w.exportName)) ||
      !Array.isArray(w.connections)) throw new Error('服务端快照格式不兼容')
  const center = dual && w.centerIp ? validateEndpoint({ ip: w.centerIp, port: w.centerPort }) : undefined
  const clients = w.connections.map((c: Connection) => ({ ...c, ...rates(c), exportName: dual ? c.exportName ?? '' : w.exportName,
    duration: duration(w.sampledAtMs - c.attachedAtMs) }))
  const server = { ...rates(w), ip: w.ip, port: w.port, exportName: w.exportName, uptime: duration(w.sampledAtMs - w.startedAtMs),
    mounts: w.mounts, readBytes: w.readBytes, writeBytes: w.writeBytes, peakInFlight: w.peakInFlight,
    peakQueued: w.peakQueued, errors: w.errors, cache: w.cache }
  const snapshot: Snapshot = { server, clients, instance: [w.ip, w.port, w.pid, w.startedAtMs].join('/'),
    second: Math.floor(w.sampledAtMs / 1000) - 1, catalog: null, legacyDual,
    activeSuperIp: typeof w.activeSuperIp === 'string' ? w.activeSuperIp : null,
    settings: { ip: w.ip, port: w.port, source, game, center, writeback: w.writeback, cacheMiB: w.cacheMiB ?? defaultSettings.cacheMiB } }
  try { snapshot.catalog = await readCatalog(w.writeback, source[0]) }
  catch (error) { snapshot.catalogError = '读取还原点目录失败　' + errorMessage(error) }
  const gameStateId = /^Volume\{[a-fA-F0-9-]{36}\}$/.test(w.gameStateId) ? String(w.gameStateId) : undefined
  return { snapshot, drive: w.writeback as string, gameStateId }
}

export function errorMessage(error: unknown) { return error instanceof Error ? error.message : String(error) }

let pendingRead: ReturnType<typeof readSnapshot> | undefined
async function withReadTimeout(reading: ReturnType<typeof readSnapshot>) {
  let timer: NodeJS.Timeout | undefined
  const timeout = new Promise<never>((_, reject) => { timer = setTimeout(() => reject(new Error('读取服务端快照超时')), 4000) })
  try { return await Promise.race([reading, timeout]) } finally { clearTimeout(timer) }
}
function poll() {
  return withReadTimeout(pendingRead ??= readSnapshot().finally(() => { pendingRead = undefined }))
}
export async function getSnapshot() {
  try { return (await (launching ?? poll())).snapshot } catch (error) {
    const code = (error as NodeJS.ErrnoException).code
    if (code === 'ENOENT') throw new Error('本机服务端尚未启动')
    if (code === 'EACCES' || code === 'EPERM') throw new Error(unreadableServer + '，请使用管理员权限打开控制台')
    throw error
  }
}

async function findServerExe() {
  const specified = option('server-exe')
  if (specified && !isAbsolute(specified)) throw new Error('--server-exe 需要绝对路径')
  const paths = specified ? [specified] : [
    join(process.resourcesPath, 'mini-server.exe'),
    ...['Release', 'Debug'].map(config => join(__dirname, '../../..', 'out', 'x64', config, 'mini-server.exe'))
  ]
  for (const path of paths) {
    try { await access(path); return path } catch { /* 继续查找构建输出 */ }
  }
  throw new Error('找不到 mini-server.exe，请用 --server-exe 指定服务端程序')
}

const sleep = (ms: number) => new Promise<void>(done => setTimeout(done, ms))
function normalizeSettings(s: LaunchSettings): LaunchSettings {
  if (!s || typeof s.ip !== 'string' || !isIPv4(s.ip.trim())) throw new Error('请输入有效的监听 IPv4 地址')
  if (!Number.isInteger(s.port) || s.port < 1 || s.port > 65535) throw new Error('端口范围为 1 至 65535')
  const drive = (name: string) => {
    if (typeof name !== 'string' || !/^[A-Za-z]:?$/.test(name.trim())) throw new Error('盘符格式应为 F 或 F:')
    return name.trim()[0].toUpperCase() + ':'
  }
  const source = drive(s.source), writeback = drive(s.writeback)
  const game = s.game ? drive(s.game) : undefined
  const center = game && s.center ? validateEndpoint(s.center) : undefined
  if (source === writeback || game === source || game === writeback) throw new Error('镜像盘、游戏盘和回写盘需要使用不同的卷')
  if (!Number.isSafeInteger(s.cacheMiB) || s.cacheMiB < 0 || s.cacheMiB >= 2 ** 44)
    throw new Error('缓存容量须为有效的非负整数')
  return { ip: s.ip.trim(), port: s.port, source, game, center, writeback, cacheMiB: s.cacheMiB }
}

let launching: ReturnType<typeof readSnapshot> | undefined
let managedChild: ReturnType<typeof spawn> | undefined

async function launch(settings: LaunchSettings) {
  const { ip, port, source, game, center, writeback, cacheMiB } = settings
  const endpoint = { name: prefix + ip + '.' + port, ip, port }
  const connect = async () => {
    const state = await withReadTimeout(readSnapshot(endpoint))
    const actual = state.snapshot.settings
    if (source !== actual.source || game !== actual.game || writeback !== actual.writeback || cacheMiB !== actual.cacheMiB ||
        center?.ip !== actual.center?.ip || center?.port !== actual.center?.port)
      throw new Error('此地址已有服务端在运行，配置与输入不一致')
    target = ip + ':' + port
    return state
  }
  try { return await connect() } catch (error) {
    if ((error as NodeJS.ErrnoException).code !== 'ENOENT') throw error
  }
  if (managedChild) throw new Error('后台进程仍在运行，请等待服务端就绪')
  const exe = await findServerExe()
  const volumes = game ? ['--image', source, '--game', game] : ['--source', source]
  const centerArgs = center ? ['--center', center.ip, String(center.port)] : []
  const child = spawn(exe, [ip, String(port), ...volumes, '--writeback', writeback, '--cache-mib', String(cacheMiB), ...centerArgs],
    { windowsHide: true, detached: true, stdio: ['ignore', 'ignore', 'pipe'] })
  managedChild = child
  let stderr = '', failure = ''
  child.stderr!.setEncoding('utf8').on('data', chunk => { stderr = (stderr + chunk).slice(-2048) })
  child.once('error', error => { failure = error.message })
  child.once('close', code => {
    failure ||= stderr.includes('bind failed') ? '监听失败，请检查 IP 是否属于本机以及端口是否被占用' :
      stderr.trim() || '服务端进程已退出，退出码 ' + String(code)
    if (managedChild === child) managedChild = undefined
  })
  child.unref()
  const deadline = Date.now() + 15000
  while (Date.now() < deadline) {
    if (failure) throw new Error(failure)
    try { return await connect() } catch (error) {
      if (!['ENOENT', 'EBUSY', 'EPIPE'].includes((error as NodeJS.ErrnoException).code ?? '')) throw error
    }
    await sleep(150)
  }
  target = ip + ':' + port
  throw new Error('服务端尚未就绪，控制台将继续等待。可查看 mini-server.log 了解启动进度')
}

let managing = false
export async function startServer(settings: LaunchSettings) {
  if (launching || managing) throw new Error('正在执行服务端操作')
  launching = launch(normalizeSettings(settings))
  try { await launching; return '服务端已就绪' } finally { launching = undefined }
}

export async function runCommand(command: Command) {
  if (managing || launching) throw new Error('正在执行服务端操作')
  managing = true
  try {
    const { snapshot, drive } = await poll()
    const catalog = snapshot.catalog
    if (command?.instance !== snapshot.instance) throw new Error('服务端状态已变化，请重新选择')
    let args: string[]
    if (command.type === 'stop' && snapshot.activeSuperIp !== null) {
      const [, , pid, started] = snapshot.instance.split('/')
      args = ['console-stop', pid, started]
    } else if (!catalog) throw new Error('还原点目录暂时不可用')
    else if (command.type === 'super') {
      if (!snapshot.clients.some(c => c.id === command.id && c.ip === command.ip && c.exportName === snapshot.server.exportName) ||
          !isIPv4(command.ip) || catalog.superIp !== command.previous ||
          (catalog.pending?.ip ?? '') !== command.pendingIp) throw new Error('客户机或超管配置已变化，请重新选择')
      args = ['set-super-ip', command.ip]
    } else if (command.type === 'use' && catalog.points.some((p: Point) => p.id === command.id)) {
      args = ['points', 'use', String(command.id)]
    } else if (command.type === 'create') {
      const pending = catalog.pending
      if (!pending || catalog.superIp !== pending.ip || pending.ip !== command.pending?.ip || pending.parentId !== command.pending.parentId ||
          snapshot.clients.some(c => c.ip === pending.ip && (!c.exportName || c.exportName === snapshot.server.exportName)))
        throw new Error('请在超管卸盘后重新确认回写来源')
      if (typeof command.name !== 'string' || !command.name || /[\\/:*?"<>|\u0000-\u001f]|[. ]$/.test(command.name))
        throw new Error('还原点名称无效')
      args = ['points', 'create', pending.ip, command.name]
    } else throw new Error('所选还原点或操作无效')
    const exe = await findServerExe()
    if (command.type !== 'stop') args.push('--writeback', drive)
    try { await exec(exe, args, { windowsHide: true, encoding: 'utf8' }) }
    catch (error) { throw new Error((error as {stderr?: string}).stderr?.trim() || errorMessage(error)) }
    if (command.type === 'stop') return '正在停止服务端'
    if (command.type === 'super') return '超管配置已保存，重启服务端后按配置生效'
    return command.type === 'create' ? '已创建还原点' : '已切换当前还原点'
  } finally { managing = false }
}

type GameRequest = { instance: string; id: string }
async function gameContext(request: GameRequest) {
  if (!request || !releaseId(request.id)) throw new Error('游戏 ID 无效')
  const context = await poll()
  if (context.snapshot.instance !== request.instance || !context.gameStateId)
    throw new Error('游戏更新服务未配置或实例已变化')
  return context
}

export async function gameState(request: GameRequest) {
  const { drive, gameStateId } = await gameContext(request)
  const game = (await centerGames()).find(item => item.id === request.id)
  if (!game) return {}
  const base = join(drive + '\\', 'kimage_test', 'game_updates', gameStateId!, game.directory, game.id)
  const [applied, pending] = await Promise.all([readRecord(join(base, 'version.json')), readRecord(join(base, 'pending.json'))])
  return { applied: applied?.version, pending: pending?.version }
}

let updating = false
export async function gameUpdate(request: GameRequest) {
  if (updating) throw new Error('已有游戏更新任务正在运行')
  updating = true
  try {
    const { snapshot } = await gameContext(request)
    const { ip, port } = snapshot.server
    const { stdout } = await exec(await findServerExe(), ['update', request.id, ip, String(port)], { windowsHide: true, encoding: 'utf8' })
    const result = /^OK [^ ]+ ([^ ]+) reused_bytes=(\d+) downloaded_bytes=(\d+)$/.exec(stdout.trim())
    if (!result) throw new Error('游戏更新结果格式无效')
    return { version: result[1], reused: Number(result[2]), downloaded: Number(result[3]) }
  } catch (error) {
    const output = error as { stdout?: string; stderr?: string }
    throw new Error(output.stdout?.trim() || output.stderr?.trim() || errorMessage(error))
  } finally { updating = false }
}
