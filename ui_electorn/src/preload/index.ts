import { contextBridge, ipcRenderer } from 'electron'
import type { ConsoleApi } from '../shared/console'

const api: ConsoleApi = {
  snapshot: () => ipcRenderer.invoke('console:snapshot'),
  start: settings => ipcRenderer.invoke('console:start', settings),
  command: command => ipcRenderer.invoke('console:command', command)
}
contextBridge.exposeInMainWorld('diskConsole', api)
