import type { Client, ConsoleApi, Point, Sample, Snapshot } from "../shared/console"
import { defaultSettings } from "../shared/console"
const GiB = 1024 ** 3
const gib = (value: number) => Math.round(value * GiB)

export const demoClients: Client[] = [
  {
    id: 12, ip: '172.16.96.47', port: 52108, exportName: 'F', duration: '48 分 12 秒',
    readRate: 31.4, writeRate: 3.6, readIops: 685, writeIops: 142,
    inFlight: 4, queued: 1, p95ReadUs: 500, p95WriteUs: 1000,
    mountP95ReadUs: 750, mountP95WriteUs: 1500,
    clientP95ReadUs: 1000, clientP95WriteUs: 2000,
    readBytes: gib(6.2), writeBytes: gib(0.74), localReadBytes: gib(1.8), localWriteBytes: gib(0.35),
    clientReadBytes: gib(6.2) + gib(1.8), clientWriteBytes: gib(0.74) + gib(0.35), reports: 2416
  },
  {
    id: 14, ip: '172.16.96.48', port: 51962, exportName: 'F', duration: '26 分 35 秒',
    readRate: 12.7, writeRate: 2.8, readIops: 312, writeIops: 96,
    inFlight: 2, queued: 0, p95ReadUs: 250, p95WriteUs: 500,
    mountP95ReadUs: 350, mountP95WriteUs: 900,
    clientP95ReadUs: 500, clientP95WriteUs: 1000,
    readBytes: gib(2.4), writeBytes: gib(0.38), localReadBytes: gib(0.66), localWriteBytes: gib(0.12),
    clientReadBytes: gib(2.4) + gib(0.66), clientWriteBytes: gib(0.38) + gib(0.12), reports: 1382
  }
]

export const initialPoints: Point[] = [
  { id: 0, name: '基础盘', parentId: null },
  { id: 1, name: '初始软件环境', parentId: 0 },
  { id: 2, name: '游戏资源更新', parentId: 1 },
  { id: 3, name: '十二月稳定版', parentId: 2 }
]

export const serverInfo = {
  ip: '172.16.96.46', port: 11809, exportName: 'F', uptime: '3 小时 24 分',
  mounts: 14, readBytes: gib(18.64), writeBytes: gib(2.51),
  peakInFlight: 13, peakQueued: 5, errors: 0, initialCurrentPoint: 3
}

export const pendingWriteback = { ip: demoClients[0].ip, parentId: 2 }

// 固定的一次采样，便于在修改布局后直接对照同一组数值。速率单位为 MiB/s。
const readSeries = [
  19.5, 20.1, 19.8, 23.5, 22.8, 21.2, 22.4, 30.5, 32.1, 29.3,
  35.6, 31.5, 29.9, 30.7, 26.4, 22.5, 21.6, 23.8, 27.9, 29.5,
  33.7, 31.2, 34.8, 45.1, 47.3, 42.6, 45.3, 51.7, 49.1, 44.9,
  39.6, 43.2, 37.3, 32.5, 34.2, 30.7, 26.5, 28.2, 31.1, 30.8,
  36.4, 40.1, 38.8, 43.6, 48.1, 51.2, 47.7, 53.8, 58.3, 54.7,
  51.1, 48.9, 53.2, 49.3, 46.8, 48.7, 43.6, 42.2, 45.0, 44.1
]
const writeSeries = [
  3.1, 3.5, 3.3, 4.8, 4.4, 4.0, 4.6, 5.0, 5.7, 5.3,
  7.8, 5.9, 5.3, 6.2, 4.4, 3.8, 4.1, 3.5, 4.4, 4.6,
  5.0, 5.3, 6.8, 7.2, 7.8, 7.4, 8.1, 10.4, 9.3, 8.9,
  8.7, 7.8, 6.3, 5.9, 6.5, 5.8, 4.5, 4.7, 5.4, 5.1,
  6.4, 6.6, 6.7, 7.3, 9.5, 9.1, 7.8, 8.5, 10.3, 9.1,
  7.9, 8.2, 9.0, 7.3, 6.2, 6.7, 7.1, 6.8, 6.2, 6.4
]
const lastMinute = readSeries.map((read, i) => ({ read, write: writeSeries[i] }))
// 每秒一个演示采样，包含十分钟前与当前两个端点。
const earlierCount = 10 * 60 + 1 - lastMinute.length
const earlierSamples = Array.from({ length: earlierCount }, (_, i) => {
  const read = 28 + 10 * Math.sin(i / 43) + 6 * Math.sin(i / 11) + 2 * Math.sin(i / 2)
  const write = 6 + 2 * Math.cos(i / 23) + 1.4 * Math.sin(i / 7)
  const weight = Math.min(1, (earlierCount - i) / 15)
  return {
    read: lastMinute[0].read + weight * (read - lastMinute[0].read),
    write: lastMinute[0].write + weight * (write - lastMinute[0].write)
  }
})
export const throughputHistory: Sample[] = [...earlierSamples, ...lastMinute]

export function previewApi(): ConsoleApi {
  const sum = (key: 'readRate' | 'writeRate' | 'readIops' | 'writeIops' | 'inFlight' | 'queued') =>
    demoClients.reduce((t, c) => t + c[key], 0)
  let activeSuperIp = pendingWriteback.ip, running = true
  let settings = { ...defaultSettings, ip: serverInfo.ip }
  let centerRunning = true
  let releases = [{ id: 'pvz-hybrid', directory: '植物大战僵尸杂交版', version: '0.32.1' }]
  const applied = new Map<string, string>()
  let catalog = { points: initialPoints, currentId: serverInfo.initialCurrentPoint, pending: pendingWriteback as typeof pendingWriteback | null, superIp: activeSuperIp }
  const server = { ...serverInfo, readRate: sum('readRate'), writeRate: sum('writeRate'), readIops: sum('readIops'),
    writeIops: sum('writeIops'), inFlight: sum('inFlight'), queued: sum('queued') }
  return {
    async minimize() { return { ok: true, value: undefined } },
    async centerStatus() { return { ok: true, value: centerRunning } },
    async centerStart() { centerRunning = true; return { ok: true, value: undefined } },
    async centerStop() { centerRunning = false; return { ok: true, value: undefined } },
    async centerGames() { return { ok: true, value: releases } },
    async chooseGameFolder(first) { return { ok: true, value: first ? 'D:\\ksource_test\\新游戏' : 'D:\\版本来源' } },
    async centerPublish(request) {
      const current = releases.find(item => item.id === request.id)
      releases = releases.filter(item => item.id !== request.id).concat({
        id: request.id, version: request.version, directory: current?.directory ?? request.directory.split('\\').pop()!
      })
      return { ok: true, value: undefined }
    },
    async gameState(request) { return { ok: true, value: { applied: applied.get(request.id) } } },
    async gameUpdate(request) {
      const game = releases.find(item => item.id === request.id)
      if (!game) return { ok: false, message: '中心未发布该游戏' }
      applied.set(game.id, game.version)
      return { ok: true, value: { version: game.version, reused: 1024 ** 2, downloaded: 0 } }
    },
    async snapshot() {
      if (!running) return { ok: false, message: '本机服务端尚未启动' }
      const capacityBytes = settings.cacheMiB * 1024 ** 2
      const cache = { usedBytes: Math.min(capacityBytes, 182 * 1024 ** 2), hitBytes: capacityBytes ? gib(12.8) : 0,
        readBytes: gib(16), privateReadBytes: gib(2.64) }
      const exportName = settings.game ? 'image' : settings.source[0]
      const clients = demoClients.map(client => ({ ...client, exportName }))
      if (settings.game) clients.push({ ...demoClients[0], id: 15, exportName: 'game' })
      const value: Snapshot = { server: { ...server, ip: settings.ip, port: settings.port, exportName, cache }, clients, catalog, instance: 'preview', second: 600, activeSuperIp, settings }
      return { ok: true, value }
    },
    async start(next) {
      settings = next
      running = true
      activeSuperIp = catalog.superIp
      if (catalog.pending && catalog.pending.ip !== activeSuperIp) catalog = { ...catalog, pending: null }
      return { ok: true, value: '服务端已就绪' }
    },
    async command(cmd) {
      if (cmd.type === 'stop') { running = false; return { ok: true, value: '服务端已停止' } }
      if (cmd.type === 'super') { catalog = { ...catalog, superIp: cmd.ip }; return { ok: true, value: '超管配置已保存' } }
      if (cmd.type === 'use') catalog = { ...catalog, currentId: cmd.id }
      else if (catalog.pending) {
        const id = catalog.points[catalog.points.length - 1].id + 1
        catalog = { ...catalog, points: [...catalog.points, { id, name: cmd.name, parentId: catalog.pending.parentId }], currentId: id, pending: null }
      }
      return { ok: true, value: cmd.type === 'use' ? '已切换当前还原点' : '已创建还原点' }
    }
  }
}
