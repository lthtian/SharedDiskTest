import { access, copyFile, cp, mkdir, readFile, readdir, writeFile } from 'node:fs/promises'
import { execFileSync } from 'node:child_process'
import { basename, join, resolve } from 'node:path'
import { fileURLToPath } from 'node:url'

const root = fileURLToPath(new URL('../', import.meta.url))
const runtime = join(root, 'node_modules', 'electron', 'dist')
const native = process.argv[2] ? resolve(process.argv[2]) : join(root, '../out/x64/Release')
const output = process.argv[3] ? resolve(process.argv[3]) : join(root, 'out', 'SharedDiskConsole')
const server = join(native, 'mini-server.exe')
const center = join(native, 'mini-center.exe')
const app = join(output, 'resources', 'app')
await access(server)
await access(center)
await mkdir(app, { recursive: true })
await cp(runtime, output, { recursive: true,
  filter: file => !['electron.exe', 'default_app.asar'].includes(basename(file)) })
await copyFile(join(runtime, 'electron.exe'), join(output, 'SharedDiskConsole.exe'))
// 与参考桌面项目一致，通过 Windows 的正常 UAC 提示取得只读打开原始卷所需权限。
const sdkBin = join(process.env['ProgramFiles(x86)'], 'Windows Kits', '10', 'bin')
const versions = (await readdir(sdkBin)).filter(s => /^10\.0\.\d+\.\d+$/.test(s)).sort((a, b) => b.localeCompare(a, 'en', { numeric: true }))
let mt
for (const version of versions) {
  const tool = join(sdkBin, version, 'x64', 'mt.exe')
  try { await access(tool); mt = tool; break } catch { /* 部分 SDK 只安装了头文件 */ }
}
if (!mt) throw new Error('打包需要 Windows SDK 中的 mt.exe')
const launcher = join(output, 'SharedDiskConsole.exe')
const manifest = join(output, 'SharedDiskConsole.manifest')
execFileSync(mt, ['-nologo', '-inputresource:' + launcher + ';#1', '-out:' + manifest], { windowsHide: true })
let xml = await readFile(manifest, 'utf8')
if (xml.includes('requestedExecutionLevel')) {
  xml = xml.replace(/(<requestedExecutionLevel\b[^>]*\blevel=")[^"]+"/, '$1requireAdministrator"')
} else {
  xml = xml.replace('</assembly>', '<trustInfo xmlns="urn:schemas-microsoft-com:asm.v3"><security><requestedPrivileges><requestedExecutionLevel level="requireAdministrator" uiAccess="false"/></requestedPrivileges></security></trustInfo></assembly>')
}
await writeFile(manifest, xml)
execFileSync(mt, ['-nologo', '-manifest', manifest, '-outputresource:' + launcher + ';#1'], { windowsHide: true })
for (const part of ['main', 'preload', 'renderer'])
  await cp(join(root, 'out', part), join(app, 'out', part), { recursive: true })
await writeFile(join(app, 'package.json'), JSON.stringify({ name: 'shareddisk-console', version: '0.1.0', main: 'out/main/index.js' }))
await copyFile(server, join(output, 'resources', 'mini-server.exe'))
await copyFile(center, join(output, 'resources', 'mini-center.exe'))
await copyFile(join(root, '../third_party/wnbd/LICENSE'), join(output, 'resources', 'SharedDiskTest-LICENSE.txt'))
console.log(join(output, 'SharedDiskConsole.exe'))
