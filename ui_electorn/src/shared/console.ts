export type Sample = { read: number; write: number }
export type Point = { id: number; name: string; parentId: number | null }
export type Pending = { ip: string; parentId: number }
export type Catalog = { points: Point[]; currentId: number; pending: Pending | null; superIp: string }
export type Endpoint = { ip: string; port: number }
export type LaunchSettings = Endpoint & { source: string; game?: string; center?: Endpoint; writeback: string; cacheMiB: number }
export const defaultCenter: Endpoint = { ip: '192.168.234.1', port: 11810 }
export const unreadableServer = '已检测到服务端运行，但无法读取状态'
export const defaultSettings: LaunchSettings = { ip: defaultCenter.ip, port: 11809, source: 'F:', game: 'G:', center: defaultCenter, writeback: 'D:', cacheMiB: 256 }
export type GameRelease = { id: string; directory: string; version: string }
export type PublishRequest = { endpoint: Endpoint; id: string; version: string; directory: string; isNew: boolean }
export type GameState = { applied?: string; pending?: string }
export type GameUpdate = { version: string; reused: number; downloaded: number }
export type Rates = { readRate: number; writeRate: number; readIops: number; writeIops: number; inFlight: number; queued: number }
export type Client = Rates & {
  id: number; ip: string; port: number; exportName: string; duration: string
  p95ReadUs: number; p95WriteUs: number; clientP95ReadUs: number; clientP95WriteUs: number
  mountP95ReadUs?: number; mountP95WriteUs?: number
  recentReadSamples?: number; recentWriteSamples?: number
  mountReadSamples?: number; mountWriteSamples?: number
  readBytes: number; writeBytes: number; localReadBytes: number; localWriteBytes: number
  clientReadBytes: number; clientWriteBytes: number; reports: number
}
export type ServerInfo = Rates & {
  ip: string; port: number; exportName: string; uptime: string; mounts: number
  readBytes: number; writeBytes: number; peakInFlight: number; peakQueued: number; errors: number
  cache?: { usedBytes: number; hitBytes: number; readBytes: number; privateReadBytes?: number }
}
export type Snapshot = {
  instance: string; second: number; server: ServerInfo; clients: Client[]
  catalog: Catalog | null; catalogError?: string
  activeSuperIp: string | null; settings: LaunchSettings
  legacyDual?: boolean
}
export type Command = { instance: string } & (
  { type: 'use'; id: number } | { type: 'create'; pending: Pending; name: string } |
  { type: 'super'; id: number; ip: string; previous: string; pendingIp: string } | { type: 'stop' }
)
export type Result<T> = { ok: true; value: T } | { ok: false; message: string }
export interface ConsoleApi {
  minimize(): Promise<Result<void>>
  snapshot(): Promise<Result<Snapshot>>
  command(command: Command): Promise<Result<string>>
  start(settings: LaunchSettings): Promise<Result<string>>
  centerStatus(endpoint: Endpoint): Promise<Result<boolean>>
  centerStart(endpoint: Endpoint): Promise<Result<void>>
  centerStop(endpoint: Endpoint): Promise<Result<void>>
  centerGames(): Promise<Result<GameRelease[]>>
  chooseGameFolder(firstRelease: boolean): Promise<Result<string | null>>
  centerPublish(request: PublishRequest): Promise<Result<void>>
  gameState(request: { instance: string; id: string }): Promise<Result<GameState>>
  gameUpdate(request: { instance: string; id: string }): Promise<Result<GameUpdate>>
}
declare global {
  interface Window { diskConsole?: ConsoleApi }
}
