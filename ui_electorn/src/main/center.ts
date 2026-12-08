import { execFile, spawn } from 'node:child_process'
import { access, readFile, readdir } from 'node:fs/promises'
import { createConnection, isIPv4 } from 'node:net'
import { isAbsolute, join } from 'node:path'
import { promisify } from 'node:util'
import type { Endpoint, GameRelease, PublishRequest } from '../shared/console'

const exec = promisify(execFile)
export const sourceRoot = 'D:\\ksource_test'
const library = 'D:\\ksource_test_published'
const ping = Buffer.from('\0\0\0\x04ping')
const identity = Buffer.from('\0\0\0\x02ok\0\0\0\x15SharedDiskTest.Center')
// 旧协议的命令与游戏 ID 在单独的连接上发送。
const legacyProbe = Buffer.from('\0\0\0\x0dconsole-probe\0\0\0\x0dconsole-probe')
const legacyIdentity = Buffer.from('\0\0\0\x05error\0\0\0\x1bunsupported release request')

export function validateEndpoint(value: Endpoint) {
  if (!value || !isIPv4(value.ip) || !Number.isInteger(value.port) || value.port < 1 || value.port > 65535)
    throw new Error('请输入有效的 IPv4 地址和端口')
  return value
}

export function releaseId(value: unknown): value is string {
  return typeof value === 'string' && /^(?!\.)[a-z0-9._-]{1,64}(?<!\.)$/.test(value) &&
    !/^(con|prn|aux|nul|com[1-9]|lpt[1-9])(?:\.|$)/i.test(value)
}

export function gameDirectory(value: unknown): value is string {
  return typeof value === 'string' && !!value && !/[\\/:*?"<>|\u0000-\u001f]|[. ]$/.test(value)
}

export async function readRecord(path: string) {
  try { return JSON.parse(await readFile(path, 'utf8')) }
  catch (error) { if ((error as NodeJS.ErrnoException).code === 'ENOENT') return undefined; throw error }
}

export async function centerGames(): Promise<GameRelease[]> {
  const folders = await readdir(library, { withFileTypes: true }).catch(error => {
    if (error.code === 'ENOENT') return []
    throw error
  })
  const releases = await Promise.all(folders.filter(folder => folder.isDirectory() && releaseId(folder.name)).map(async folder => {
    const record = await readRecord(join(library, folder.name, 'latest.json'))
    if (!record) return undefined
    if (!releaseId(record.version) || !gameDirectory(record.directory)) throw new Error('发布库记录无效 ' + folder.name)
    return { id: folder.name, directory: record.directory, version: record.version }
  }))
  return releases.filter((release): release is GameRelease => !!release).sort((a, b) => a.directory.localeCompare(b.directory, 'zh-CN'))
}

function probeCenter({ ip, port }: Endpoint, request: Buffer, expected: Buffer) {
  return new Promise<'matched' | 'unreachable' | 'unexpected'>(resolve => {
    const socket = createConnection({ host: ip, port })
    let received = Buffer.alloc(0)
    let connected = false
    const finish = (result: 'matched' | 'unreachable' | 'unexpected') => {
      clearTimeout(timer)
      resolve(result)
      socket.destroy()
    }
    const incomplete = () => finish(connected ? 'unexpected' : 'unreachable')
    const timer = setTimeout(incomplete, 800)
    socket.once('close', incomplete)
    socket.once('connect', () => { connected = true; socket.write(request) })
    socket.once('error', incomplete)
    socket.on('data', chunk => {
      received = Buffer.concat([received, chunk])
      if (received.equals(expected)) finish('matched')
      else if (!expected.subarray(0, received.length).equals(received)) finish('unexpected')
    })
  })
}

export async function centerStatus(endpoint: Endpoint) {
  const address = validateEndpoint(endpoint)
  const status = await probeCenter(address, ping, identity)
  if (status !== 'unexpected') return status === 'matched'
  return await probeCenter(address, legacyProbe, legacyIdentity) === 'matched'
}

async function findCenterExe() {
  for (const path of [join(process.resourcesPath, 'mini-center.exe'),
    ...['Release', 'Debug'].map(config => join(__dirname, '../../..', 'out', 'x64', config, 'mini-center.exe'))]) {
    try { await access(path); return path } catch { /* 继续查找 */ }
  }
  throw new Error('找不到 mini-center.exe，请先构建 Center 项目')
}

let starting = false
let stopping = false
let publishing = false
export async function centerStart(endpoint: Endpoint) {
  const { ip, port } = validateEndpoint(endpoint)
  if (starting || stopping) throw new Error('正在执行中心服务操作')
  starting = true
  try {
    if (await centerStatus(endpoint)) return
    const child = spawn(await findCenterExe(), ['serve', ip, String(port)],
      { windowsHide: true, detached: true, stdio: ['ignore', 'ignore', 'pipe'] })
    let error = '', stderr = ''
    child.stderr!.setEncoding('utf8').on('data', data => { stderr = (stderr + data).slice(-2048) })
    child.once('error', reason => { error = reason.message })
    child.once('close', code => { error ||= stderr.trim() || '中心服务已退出，退出码 ' + code })
    child.unref()
    for (let attempt = 0; attempt < 12; ++attempt) {
      if (error) throw new Error(error)
      if (await centerStatus(endpoint)) return
      await new Promise(resolve => setTimeout(resolve, 200))
    }
    throw new Error(error || '中心服务未就绪，请检查监听地址和端口')
  } finally { starting = false }
}

export async function centerStop(endpoint: Endpoint) {
  const { ip, port } = validateEndpoint(endpoint)
  if (starting || stopping || publishing) throw new Error('正在执行中心服务操作')
  stopping = true
  try {
    await exec(await findCenterExe(), ['stop', ip, String(port)], { windowsHide: true, encoding: 'utf8', timeout: 4000 })
    for (let attempt = 0; attempt < 10; ++attempt) {
      if (!await centerStatus(endpoint)) return
      await new Promise(resolve => setTimeout(resolve, 200))
    }
    throw new Error('中心服务尚未退出，请稍后查看状态')
  } catch (error) {
    const stderr = (error as { stderr?: string }).stderr?.trim()
    if (stderr === 'center stop event not found') {
      if (!await centerStatus(endpoint)) return
      throw new Error('当前中心未提供停止接口，请在启动它的终端按 Ctrl+C，再通过新版控制台启动')
    }
    throw stderr ? new Error(stderr) : error
  } finally { stopping = false }
}

export async function centerPublish(request: PublishRequest) {
  if (publishing || stopping) throw new Error('正在执行中心服务操作')
  if (!request || !releaseId(request.id) || !releaseId(request.version) ||
      typeof request.directory !== 'string' || !isAbsolute(request.directory)) throw new Error('游戏 ID、版本号或源目录无效')
  publishing = true
  try {
    if (!await centerStatus(request.endpoint)) throw new Error('请先启动本机中心服务')
    const existing = (await centerGames()).some(game => game.id === request.id)
    if (existing === request.isNew) throw new Error(existing ? '游戏 ID 已存在，请从列表选择' : '游戏资源已变化，请刷新列表')
    await exec(await findCenterExe(), ['publish', request.id, request.version, '--from', request.directory],
      { windowsHide: true, encoding: 'utf8' })
  } catch (error) {
    const stderr = (error as { stderr?: string }).stderr?.trim()
    throw stderr ? new Error(stderr) : error
  } finally { publishing = false }
}
