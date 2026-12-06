import { readFile, writeFile } from 'node:fs/promises'

// 浏览器可直接以 file:// 打开；桌面原型与单文件预览使用同一次构建。
const renderer = new URL('../out/renderer/', import.meta.url)
let page = await readFile(new URL('index.html', renderer), 'utf8')
page = page.replace('<html ', '<html data-window-preview ')
const script = page.match(/<script\b[^>]*\bsrc="([^"]+)"[^>]*><\/script>/i)
const sheet = page.match(/<link\b[^>]*\bhref="([^"]+\.css)"[^>]*>/i)
if (!script || !sheet) throw new Error('预览构建缺少脚本或样式')
const load = asset => readFile(new URL(asset, renderer), 'utf8')
const [js, css, fontLicense] = await Promise.all([load(script[1]), load(sheet[1]), load('Inter-LICENSE.txt')])
page = page.replace(sheet[0], () => '<style>' + css + '</style>')
page = page.replace(script[0], '')
page = page.replace('</head>', () => '<!--\n' + fontLicense + '\n-->\n</head>')
page = page.replace('</body>', () => '<script type="module">' + js.replace(/<\/script/gi, '<\\/script') + '</script>\n</body>')
await writeFile(new URL('../preview.html', import.meta.url), page)
