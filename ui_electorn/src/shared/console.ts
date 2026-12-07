export type Sample = { read: number; write: number }
export type Point = { id: number; name: string; parentId: number | null }
export type Pending = { ip: string; parentId: number }
export type Catalog = { points: Point[]; currentId: number; pending: Pending | null; superIp: string }
export type LaunchSettings = { ip: string; port: number; source: string; writeback: string; cacheMiB: number }
export const defaultSettings: LaunchSettings = { ip: '192.168.234.1', port: 11809, source: 'F:', writeback: 'D:', cacheMiB: 256 }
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
}
declare global {
  interface Window { diskConsole?: ConsoleApi }
}
