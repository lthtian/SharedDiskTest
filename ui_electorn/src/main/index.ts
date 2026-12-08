import { app, BrowserWindow, dialog, ipcMain, Menu, nativeTheme } from 'electron'
import { join } from 'node:path'
import { pathToFileURL } from 'node:url'
import { errorMessage, gameState, gameUpdate, getSnapshot, runCommand, startServer } from './backend'
import { centerGames, centerPublish, centerStart, centerStatus, centerStop, sourceRoot } from './center'
import type { Command, LaunchSettings } from '../shared/console'

function openConsole() {
  const html = join(__dirname, '../renderer/index.html')
  const devUrl = !app.isPackaged && process.env.ELECTRON_RENDERER_URL
  const pageUrl = devUrl ? new URL(devUrl).href : pathToFileURL(html).href
  const window = new BrowserWindow({
    frame: false,
    width: 900,
    height: 560,
    minWidth: 640,
    minHeight: 400,
    backgroundColor: '#f8f8f4',
    title: 'SharedDiskTest 服务端控制台',
    show: false,
    webPreferences: { preload: join(__dirname, '../preload/index.js'), sandbox: true, contextIsolation: true, nodeIntegration: false }
  })
  window.once('ready-to-show', () => window.show())
  window.webContents.setWindowOpenHandler(() => ({ action: 'deny' }))
  window.webContents.on('will-navigate', (event, url) => { if (url !== pageUrl) event.preventDefault() })
  const handle = <T>(channel: string, action: (argument: T) => Promise<unknown>) => {
    ipcMain.handle(channel, async (event, argument: T) => {
      if (event.sender !== window.webContents || event.senderFrame !== event.sender.mainFrame ||
          event.senderFrame.url !== pageUrl) throw new Error('未知控制台页面')
      try { return { ok: true, value: await action(argument) } }
      catch (error) { return { ok: false, message: errorMessage(error) } }
    })
  }
  handle('console:snapshot', getSnapshot)
  handle<LaunchSettings>('console:start', startServer)
  handle<Command>('console:command', runCommand)
  handle('console:minimize', async () => window.minimize())
  handle('center:status', centerStatus)
  handle('center:start', centerStart)
  handle('center:stop', centerStop)
  handle('center:games', centerGames)
  handle('center:publish', centerPublish)
  handle<boolean>('center:folder', async firstRelease => {
    const selection = await dialog.showOpenDialog(window, {
      title: '选择游戏版本目录', defaultPath: firstRelease ? sourceRoot : undefined, properties: ['openDirectory']
    })
    return selection.canceled ? null : selection.filePaths[0] ?? null
  })
  handle('game:state', gameState)
  handle('game:update', gameUpdate)
  return window.loadURL(pageUrl)
}

app.whenReady().then(() => {
  nativeTheme.themeSource = 'light'
  Menu.setApplicationMenu(null)
  return openConsole()
}).catch(error => {
  console.error(error)
  app.exit(1)
})
app.on('window-all-closed', () => app.quit())
