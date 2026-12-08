import { contextBridge, ipcRenderer } from 'electron'
import type { ConsoleApi } from '../shared/console'

const api: ConsoleApi = {
  minimize: () => ipcRenderer.invoke('console:minimize'),
  snapshot: () => ipcRenderer.invoke('console:snapshot'),
  start: settings => ipcRenderer.invoke('console:start', settings),
  command: command => ipcRenderer.invoke('console:command', command),
  centerStatus: endpoint => ipcRenderer.invoke('center:status', endpoint),
  centerStart: endpoint => ipcRenderer.invoke('center:start', endpoint),
  centerStop: endpoint => ipcRenderer.invoke('center:stop', endpoint),
  centerGames: () => ipcRenderer.invoke('center:games'),
  chooseGameFolder: firstRelease => ipcRenderer.invoke('center:folder', firstRelease),
  centerPublish: request => ipcRenderer.invoke('center:publish', request),
  gameState: request => ipcRenderer.invoke('game:state', request),
  gameUpdate: request => ipcRenderer.invoke('game:update', request)
}
contextBridge.exposeInMainWorld('diskConsole', api)
