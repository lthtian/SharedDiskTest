import { useEffect, useId, useRef, useState } from "react";
import type { FormEvent, ReactNode } from "react";
import { api, preview, useConsole } from "./useConsole";
import type { History } from "./useConsole";
import type { Client, Pending, Point, Sample, ServerInfo, Snapshot } from "../shared/console";
import { defaultSettings, unreadableServer } from "../shared/console";
import { StartServer } from "./StartServer";
import { CenterPage, GameUpdatePanel } from "./GameServices";
import "./console.css";

const icons = {
  person: <><circle cx="12" cy="7" r="4" /><path d="M4 21v-2a8 8 0 0 1 16 0v2" /></>,
  disk: <><ellipse cx="12" cy="5" rx="7.5" ry="3" /><path d="M4.5 5v7c0 1.7 3.4 3 7.5 3s7.5-1.3 7.5-3V5M4.5 12v7c0 1.7 3.4 3 7.5 3s7.5-1.3 7.5-3v-7M8 10.8h.01M8 17.8h.01" /></>,
  grid: <><rect x="3.5" y="3.5" width="6.5" height="6.5" rx="1.2" /><rect x="14" y="3.5" width="6.5" height="6.5" rx="1.2" /><rect x="3.5" y="14" width="6.5" height="6.5" rx="1.2" /><rect x="14" y="14" width="6.5" height="6.5" rx="1.2" /></>,
  monitor: <><rect x="3" y="4" width="18" height="13" rx="2" /><path d="M8 21h8m-4-4v4" /></>,
  layers: <path d="m12 3 9 5-9 5-9-5 9-5ZM3 12l9 5 9-5M3 16l9 5 9-5" />,
  server: <><rect x="3" y="4" width="18" height="7" rx="1.6" /><rect x="3" y="13" width="18" height="7" rx="1.6" /><path d="M7 7.5h.01M7 16.5h.01M11 7.5h6M11 16.5h6" /></>,
  down: <path d="M12 4v15m-5-5 5 5 5-5" />,
  up: <path d="M12 20V5m-5 5 5-5 5 5" />,
  pulse: <path d="M3 13h4l3-7 4 12 3-5h4" />,
  right: <path d="m9 18 6-6-6-6" />,
  arrow: <path d="M4 12h15m-5-5 5 5-5 5" />,
  plus: <path d="M12 5v14M5 12h14" />,
  branch: <><path d="M6 4v8a5 5 0 0 0 5 5h6" /><circle cx="19" cy="17" r="2" /></>,
  check: <path d="m5 12 4 4L19 6" />,
  minimize: <path d="M5 12h14" />,
  close: <path d="m6 6 12 12M6 18 18 6" />,
};

type IconName = keyof typeof icons;
const pages = [
  { id: "center", label: "中心服务", icon: "server" },
  { id: "overview", label: "服务端总览", icon: "grid" },
  { id: "clients", label: "客户机", icon: "monitor" },
  { id: "points", label: "还原点", icon: "layers" },
] as const;
type Page = typeof pages[number]["id"];
type PointAction = { type: "use"; point: Point } | { type: "create"; pending: Pending };
type RoleAction = { type: "super"; id: number; ip: string; previous: string; pendingIp: string };
type ConsoleAction = PointAction | RoleAction | { type: "stop"; online: number };

const integers = new Intl.NumberFormat("zh-CN", { useGrouping: false });
const decimals = new Intl.NumberFormat("zh-CN", { minimumFractionDigits: 1, maximumFractionDigits: 1 });

function Icon({ name, size = 18 }: { name: IconName; size?: number }) {
  return (
    <svg width={size} height={size} viewBox="0 0 24 24" fill="none" stroke="currentColor"
      strokeWidth="1.6" strokeLinecap="round" strokeLinejoin="round" aria-hidden="true">
      {icons[name]}
    </svg>
  );
}

function formatBytes(value: number) {
  const units = ["B", "KiB", "MiB", "GiB", "TiB"];
  let unit = 0;
  while (value >= 1024 && unit < units.length - 1) {
    value /= 1024;
    unit += 1;
  }
  const amount = unit === 0 ? integers.format(value) : decimals.format(value);
  return `${amount} ${units[unit]}`;
}

function formatLatency(us: number, samples = us, empty = "暂无样本") {
  return samples > 0 ? `${integers.format(us)} µs` : empty;
}

function pointNameError(name: string) {
  if (/[\\/:*?"<>|\u0000-\u001f]/.test(name)) return "名称含有无效字符";
  if (/[. ]$/.test(name)) return "请去掉名称末尾的空格或句点";
  return "";
}

function PageTools({ children, action }: { children: ReactNode; action?: ReactNode }) {
  return (
    <header className="page-tools">
      <div className="page-context">{children}</div>
      {action}
    </header>
  );
}

function niceChartStep(highest: number) {
  const target = Math.max(highest * 1.07 / 4, 1);
  const magnitude = 10 ** Math.floor(Math.log10(target));
  return ([1, 2, 2.5, 5, 10].find(multiplier => multiplier * magnitude >= target) ?? 10) * magnitude;
}

const chartRanges = [
  { seconds: 30, label: "30 秒", ticks: [30, 20, 10, 0] },
  { seconds: 60, label: "1 分钟", ticks: [60, 45, 30, 15, 0] },
  { seconds: 600, label: "10 分钟", ticks: [600, 480, 360, 240, 120, 0] },
];

function timeAgo(seconds: number) {
  if (seconds === 0) return "当前";
  if (seconds < 60) return `${seconds} 秒前`;
  const rest = seconds % 60;
  return rest ? `${Math.floor(seconds / 60)} 分 ${rest} 秒前` : `${seconds / 60} 分钟前`;
}

function ThroughputChart({ history }: { history: History }) {
  const [range, setRange] = useState(chartRanges[1]);
  const [active, setActive] = useState<number | null>(null);
  const [frozenHistory, setFrozenHistory] = useState<History | null>(null);
  const uid = useId();
  const displayed = frozenHistory ?? history;
  const samples = [...Array<null>(Math.max(0, range.seconds + 1 - displayed.length)).fill(null), ...displayed.slice(-(range.seconds + 1))];
  const timeLabel = (seconds: number) => seconds === 0 && frozenHistory ? "定格时" : timeAgo(seconds);
  const lastIndex = samples.length - 1;
  const highest = Math.max(...samples.flatMap(sample => sample ? [sample.read, sample.write] : []), 0);
  const step = niceChartStep(highest);
  const width = 1000;
  const height = 200;
  const x = (index: number) => (index / Math.max(lastIndex, 1)) * width;
  const y = (value: number) => height - value / (step * 4) * height;
  const path = (key: keyof Sample) => samples.map((sample, index) => sample ?
    `${samples[index - 1] ? "L" : "M"}${x(index).toFixed(2)},${y(sample[key]).toFixed(2)}` : "").filter(Boolean).join(" ");
  const readPath = path("read");
  const writePath = path("write");
  const cursor = active === null ? null : samples[active];
  const lastSample = samples[lastIndex];

  return (
    <section className="panel chart-panel" aria-labelledby="chart-title"
      onPointerEnter={event => { if (event.pointerType === "mouse") setFrozenHistory(history); }}
      onPointerLeave={event => { if (event.pointerType === "mouse") setFrozenHistory(null); }}>
      <div className="panel-head chart-head">
        <div>
          <h2 id="chart-title">吞吐趋势</h2>
        </div>
        <div className="chart-controls">
          <div className="chart-legend" aria-label="图例">
            <span><i className="legend-key legend-key--read" />读取</span>
            <span><i className="legend-key legend-key--write" />写入</span>
          </div>
          <div className="segment" role="group" aria-label="吞吐趋势时间范围">
            {chartRanges.map(option => (
              <button key={option.seconds} type="button" aria-pressed={range === option} onClick={() => {
                setRange(option);
                setActive(null);
              }}>{option.label}</button>
            ))}
          </div>
        </div>
      </div>
      <div className="chart-body">
        <div className="chart-axis chart-y" aria-hidden="true">
          {[4, 3, 2, 1, 0].map(tick => <span key={tick}>{integers.format(step * tick)}</span>)}
        </div>
        <div className="chart-plot" tabIndex={0} aria-label="按左右方向键查看读写速率"
          onPointerMove={event => {
            const plot = event.currentTarget.getBoundingClientRect();
            const position = (event.clientX - plot.left) / plot.width;
            setActive(Math.min(Math.max(Math.round(position * lastIndex), 0), lastIndex));
          }}
          onPointerLeave={() => setActive(null)}
          onFocus={() => setActive(lastIndex)}
          onBlur={() => setActive(null)}
          onKeyDown={event => {
            if (event.key === "ArrowLeft" || event.key === "ArrowRight") {
              event.preventDefault();
              const offset = event.key === "ArrowLeft" ? -1 : 1;
              setActive(index => Math.min(Math.max((index ?? lastIndex) + offset, 0), lastIndex));
            }
          }}>
          <svg viewBox={`0 0 ${width} ${height}`} preserveAspectRatio="none" aria-hidden="true">
            <defs>
              <linearGradient id={`${uid}-read`} x1="0" x2="0" y1="0" y2="1" gradientUnits="objectBoundingBox">
                <stop offset="0%" stopColor="var(--read)" stopOpacity=".15" />
                <stop offset="100%" stopColor="var(--read)" stopOpacity="0" />
              </linearGradient>
              <linearGradient id={`${uid}-write`} x1="0" x2="0" y1="0" y2="1" gradientUnits="objectBoundingBox">
                <stop offset="0%" stopColor="var(--write)" stopOpacity=".12" />
                <stop offset="100%" stopColor="var(--write)" stopOpacity="0" />
              </linearGradient>
            </defs>
            {[0, 1, 2, 3, 4].map(tick => <line key={tick} className="chart-grid" x1={0} x2={width}
              y1={height * tick / 4} y2={height * tick / 4} />)}
            {range.ticks.map(seconds => (
              <line key={seconds} className="chart-grid chart-grid--vertical" y1={0} y2={height}
                x1={width * (1 - seconds / range.seconds)} x2={width * (1 - seconds / range.seconds)} />
            ))}
            {samples.every(Boolean) && <>
              <path d={`${readPath} L${width},${height} L0,${height} Z`} fill={`url(#${uid}-read)`} />
              <path d={`${writePath} L${width},${height} L0,${height} Z`} fill={`url(#${uid}-write)`} />
            </>}
            <path className="chart-line chart-line--read" d={readPath} />
            <path className="chart-line chart-line--write" d={writePath} />
          </svg>
          {lastSample && <div className="chart-endpoints" aria-hidden="true">
            <i className="chart-dot chart-dot--read" style={{ top: `${y(lastSample.read) / height * 100}%` }} />
            <i className="chart-dot chart-dot--write" style={{ top: `${y(lastSample.write) / height * 100}%` }} />
          </div>}
          {cursor && active !== null && (
            <div className={`chart-cursor${active > lastIndex * .65 ? " chart-cursor--left" : ""}`}
              style={{ left: `${x(active) / width * 100}%` }}>
              <i className="chart-dot chart-dot--read" style={{ top: `${y(cursor.read) / height * 100}%` }} />
              <i className="chart-dot chart-dot--write" style={{ top: `${y(cursor.write) / height * 100}%` }} />
              <div className="chart-tooltip">
                <strong>{timeLabel(lastIndex - active)}</strong>
                <div><span className="read-text">读取</span><span>{decimals.format(cursor.read)} MiB 每秒</span></div>
                <div><span className="write-text">写入</span><span>{decimals.format(cursor.write)} MiB 每秒</span></div>
              </div>
            </div>
          )}
        </div>
        <div className="chart-axis chart-x" aria-hidden="true">
          {range.ticks.map(seconds => <span key={seconds}
            style={{ left: `${100 * (1 - seconds / range.seconds)}%` }}>{timeLabel(seconds)}</span>)}
        </div>
      </div>
    </section>
  );
}

function DiskCache({ cache, capacityMiB }: { cache: ServerInfo["cache"]; capacityMiB: number }) {
  const capacity = capacityMiB * 1024 ** 2;
  const sharedOnly = cache?.privateReadBytes !== undefined;
  return (
    <section className="disk-cache" aria-labelledby="disk-cache-title">
      <div>
        <h2 id="disk-cache-title">{sharedOnly ? "共享磁盘缓存" : "磁盘缓存"}</h2>
        {cache && capacity === 0 && <p>缓存已关闭</p>}
        {cache && capacity > 0 && <>
          <p>已用 <b>{formatBytes(cache.usedBytes)}</b>　共 {formatBytes(capacity)}</p>
          <progress aria-label="磁盘缓存占用" value={cache.usedBytes} max={capacity} />
        </>}
      </div>
      {!cache ? <p>当前服务端版本未提供缓存统计</p> : (
        <dl className="cache-metrics">
          {capacity > 0 && <>
            <div title={sharedOnly ? "按基础卷和已保存还原点的累计读取字节计算" : "旧版服务端按基础卷、还原点和私有回写的累计读取字节计算"}>
              <dt>{sharedOnly ? "共享读命中率" : "累计读命中率"}</dt>
              <dd>{cache.readBytes ? decimals.format(100 * cache.hitBytes / cache.readBytes) + "%" : "暂无读取"}</dd>
            </div>
            <div><dt>累计命中读取</dt><dd>{formatBytes(cache.hitBytes)}</dd></div>
            <div><dt>累计未命中读取</dt><dd>{formatBytes(cache.readBytes - cache.hitBytes)}</dd></div>
          </>}
          {cache.privateReadBytes !== undefined && <div title="由服务端私有回写文件提供的累计读取量">
            <dt>私有回写读取</dt><dd>{formatBytes(cache.privateReadBytes)}</dd>
          </div>}
        </dl>
      )}
    </section>
  );
}

function groupClients(clients: Client[]) {
  const groups = new Map<string, Client[]>();
  for (const client of clients) {
    const group = groups.get(client.ip);
    if (group) group.push(client);
    else groups.set(client.ip, [client]);
  }
  return [...groups.values()].map(group => {
    const first = group.find(client => client.exportName === "image") ?? group[0];
    const totals = group.reduce((sum, { readRate, writeRate, inFlight }) => ({
      readRate: sum.readRate + readRate, writeRate: sum.writeRate + writeRate, inFlight: sum.inFlight + inFlight
    }), { readRate: 0, writeRate: 0, inFlight: 0 });
    return { ...first, ...totals, connections: group };
  });
}

function Overview({ data, history, current, openPage, openClient, onStop }: {
  onStop: () => void;
  data: Snapshot;
  history: History;
  current: Point | undefined;
  openPage: (page: Page) => void;
  openClient: (id: number) => void;
}) {
  const { server: serverInfo } = data;
  const clients = groupClients(data.clients);

  return (
    <>
      <PageTools action={<button className="button button--compact" disabled={data.activeSuperIp === null} onClick={onStop}>停止服务端</button>}>
        <span>{data.settings.game || data.legacyDual ? "镜像盘" : "共享卷"} <strong>{data.settings.source || "盘符未上报"}</strong></span>
        {data.settings.game && <span>游戏盘 <strong>{data.settings.game}</strong></span>}
        {data.legacyDual && <span>双盘服务在线 · 详细配置需新版服务端</span>}
        <span>运行时长 <strong>{serverInfo.uptime}</strong></span>
      </PageTools>
      <div className="monitor-strip">
        <dl className="throughput-values">
          <div>
            <dt><i className="ink-read" />读取速率</dt>
            <dd>{decimals.format(serverInfo.readRate)}<small>MiB 每秒</small></dd>
          </div>
          <div>
            <dt><i className="ink-write" />写入速率</dt>
            <dd>{decimals.format(serverInfo.writeRate)}<small>MiB 每秒</small></dd>
          </div>
        </dl>
        <ThroughputChart key={data.instance} history={history} />
      </div>
      <DiskCache cache={serverInfo.cache} capacityMiB={data.settings.cacheMiB} />
      <div className="overview-lower">
        <section aria-labelledby="bandwidth-title">
          <div className="section-head">
            <h2 id="bandwidth-title">在线客户机 <small>{clients.length} 台</small></h2>
            <button className="text-button" onClick={() => openPage("clients")}>查看详情 <Icon name="arrow" size={14} /></button>
          </div>
          <table className="client-summary">
            <thead><tr><th>客户机地址</th><th>每秒读取 MiB</th><th>每秒写入 MiB</th><th>在途</th></tr></thead>
            <tbody>{clients.map(client => (
              <tr key={client.id}>
                <th scope="row"><button className="address-button" onClick={() => openClient(client.id)}>
                  <Icon name={data.activeSuperIp === client.ip ? "person" : "monitor"} size={15} />{client.ip}
                </button></th>
                <td>{decimals.format(client.readRate)}</td><td>{decimals.format(client.writeRate)}</td><td>{client.inFlight}</td>
              </tr>
            ))}</tbody>
          </table>
          <div className="queue-line"><span>读取 IOPS <b>{serverInfo.readIops}</b></span><span>写入 IOPS <b>{serverInfo.writeIops}</b></span>
            <span>排队 <b>{serverInfo.queued} 笔</b></span></div>
        </section>
        <section aria-labelledby="totals-title">
          <div className="section-head"><h2 id="totals-title">本次运行累计</h2></div>
          <dl className="totals-grid">
            <div><dt>读取</dt><dd>{formatBytes(serverInfo.readBytes)}</dd></div>
            <div><dt>写入</dt><dd>{formatBytes(serverInfo.writeBytes)}</dd></div>
            <div><dt>盘连接</dt><dd>{serverInfo.mounts} 次</dd></div>
            <div><dt>在途峰值</dt><dd>{serverInfo.peakInFlight} 笔</dd></div>
            <div><dt>排队峰值</dt><dd>{serverInfo.peakQueued} 笔</dd></div>
            <div><dt>错误</dt><dd>{serverInfo.errors} 笔</dd></div>
          </dl>
          {current && <button className="point-link" onClick={() => openPage("points")}><Icon name="layers" size={14} />
            当前还原点 <b>#{current.id} {current.name}</b></button>}
        </section>
      </div>
    </>
  );
}

function IoTotals({ label, read, write, secondary }: { label: string; read: number; write: number; secondary?: boolean }) {
  return (
    <tr className={secondary ? "secondary-row" : ""}>
      <th scope="row">{label}</th>
      <td className="mono">{formatBytes(read)}</td>
      <td className="mono">{formatBytes(write)}</td>
    </tr>
  );
}

function ClientDetails({ client, data, setSuper }: { client: Client; data: Snapshot; setSuper: (action: RoleAction) => void }) {
  const hasReport = client.reports > 0;
  const imageConnection = client.exportName === data.server.exportName;
  const active = imageConnection && client.ip === data.activeSuperIp;
  const catalog = data.catalog;
  const selected = client.ip === catalog?.superIp;

  return (
    <section className="panel client-detail" aria-labelledby="detail-title">
      <div className="panel-head">
        <div>
          <h2 id="detail-title">{client.ip}</h2>
          <p className="connection-meta"><span>连接 #{client.id}</span><span>端口 {client.port}</span><span>已挂盘 {client.duration}</span></p>
        </div>
        <span className={`report-chip${hasReport ? " report-chip--known" : ""}`}>
          {hasReport ? `客户机已上报 ${integers.format(client.reports)} 次` : "客户机尚未上报"}
        </span>
      </div>
      {imageConnection && <div className="client-role">
        <span><Icon name={active ? "person" : "monitor"} size={15} />{data.activeSuperIp === null ? "角色未知" : active ? "超级用户" : "普通用户"}</span>
        {catalog && (active !== selected) && data.activeSuperIp !== null &&
          <small>{selected ? "重启后成为超管" : "重启后恢复普通用户"}</small>}
        {catalog && !selected && <button type="button" className="button button--compact" onClick={() =>
          setSuper({ type: "super", id: client.id, ip: client.ip, previous: catalog.superIp, pendingIp: catalog.pending?.ip ?? "" })}>设为超管</button>}
      </div>}
      <dl className="connection-stats">
        <div><dt>读取 IOPS</dt><dd className="read-text">{integers.format(client.readIops)}</dd></div>
        <div><dt>写入 IOPS</dt><dd className="write-text">{integers.format(client.writeIops)}</dd></div>
        <div><dt>当前在途</dt><dd>{integers.format(client.inFlight)} <small>笔</small></dd></div>
        <div><dt>其中排队</dt><dd>{integers.format(client.queued)} <small>笔</small></dd></div>
      </dl>
      <div className="detail-grid">
        <div className="detail-part">
          <h3>服务端观测</h3>
          <table className="io-table">
            <thead><tr><th scope="col">指标</th><th scope="col" className="read-text">读取</th><th scope="col" className="write-text">写入</th></tr></thead>
            <tbody>
              <IoTotals label="累计字节数" read={client.readBytes} write={client.writeBytes} />
              <tr>
                <th scope="row">近 10 秒 P95</th>
                <td className="mono">{formatLatency(client.p95ReadUs, client.recentReadSamples, "无读取")}</td>
                <td className="mono">{formatLatency(client.p95WriteUs, client.recentWriteSamples, "无写入")}</td>
              </tr>
              {client.mountP95ReadUs !== undefined && client.mountP95WriteUs !== undefined && (
                <tr>
                  <th scope="row">本次挂盘 P95</th>
                  <td className="mono">{formatLatency(client.mountP95ReadUs, client.mountReadSamples)}</td>
                  <td className="mono">{formatLatency(client.mountP95WriteUs, client.mountWriteSamples)}</td>
                </tr>
              )}
            </tbody>
          </table>
        </div>
        <div className="detail-part">
          <h3>客户机上报</h3>
          {hasReport ? (
            <table className="io-table">
              <thead><tr><th scope="col">指标</th><th scope="col" className="read-text">读取</th><th scope="col" className="write-text">写入</th></tr></thead>
              <tbody>
                <IoTotals label="累计完成字节数" read={client.clientReadBytes} write={client.clientWriteBytes} />
                <IoTotals label="其中本地回写" read={client.localReadBytes} write={client.localWriteBytes} secondary />
                <tr>
                  <th scope="row">P95 延迟</th>
                  <td className="mono">{formatLatency(client.clientP95ReadUs)}</td>
                  <td className="mono">{formatLatency(client.clientP95WriteUs)}</td>
                </tr>
              </tbody>
            </table>
          ) : (
            <div className="detail-empty">等待客户机上报</div>
          )}
        </div>
      </div>
    </section>
  );
}

function Clients({ data, selectedId, onSelect, setSuper }: { data: Snapshot; selectedId: number | undefined; onSelect: (id: number) => void; setSuper: (action: RoleAction) => void }) {
  const clients = groupClients(data.clients);
  const selected = clients.find(client => client.connections.some(connection => connection.id === selectedId)) ?? clients[0];
  const [selectedDisk, setSelectedDisk] = useState("image");
  const dual = !!data.settings.game;
  const connection = selected?.connections.find(client => !dual || client.exportName === selectedDisk);

  return (
    <>
      <PageTools>
        <span>当前在线挂盘 <strong className="mono">{integers.format(clients.length)}</strong> 台</span>
        <span>{dual || data.legacyDual ? "镜像盘" : "共享卷"} <strong>{data.settings.source || "盘符未上报"}</strong></span>
        {dual && <span>游戏盘 <strong>{data.settings.game}</strong></span>}
      </PageTools>
      <div className="client-layout">
        <section className="panel client-list" aria-labelledby="client-list-title">
          <div className="panel-head">
            <div><h2 id="client-list-title">在线客户机</h2><p>每秒总传输量 MiB</p></div>
          </div>
          <ul className="client-connections">
            {clients.map(client => (
              <li key={client.id}>
                <button className="client-select" type="button" aria-pressed={client.id === selected?.id}
                  onClick={() => onSelect(client.id)}>
                  <span className="client-role-icon" title={data.activeSuperIp === client.ip ? "超级用户" : data.activeSuperIp === null ? "角色未知" : "普通用户"}>
                    <Icon name={data.activeSuperIp === client.ip ? "person" : "monitor"} size={17} /></span>
                  <span className="client-select-info">
                    <span className="client-select-name mono">{client.ip}</span>
                    <span className="client-select-rates">
                      <span className="read-text">读取 <strong className="mono">{decimals.format(client.readRate)}</strong></span>
                      <span className="write-text">写入 <strong className="mono">{decimals.format(client.writeRate)}</strong></span>
                    </span>
                  </span>
                </button>
              </li>
            ))}
          </ul>
        </section>
        {selected ? <div className="client-detail">
          {data.legacyDual && <p className="release-target">此服务版本没有上报各连接的盘类型</p>}
          {dual && <div className="disk-switch" aria-label={selected.ip + " 的磁盘"}>
            {(["image", "game"] as const).map(disk => <button type="button" key={disk} aria-pressed={selectedDisk === disk}
              onClick={() => setSelectedDisk(disk)}>{disk === "image" ? "镜像盘" : "游戏盘"}
              <small>{selected.connections.some(item => item.exportName === disk) ? "已挂载" : "未挂载"}</small>
            </button>)}
          </div>}
          {connection ? <ClientDetails client={connection} data={data} setSuper={setSuper} />
            : <p className="detail-empty">{selected.ip} 的{selectedDisk === "image" ? "镜像盘" : "游戏盘"}未挂载</p>}
        </div> : <p className="detail-empty">暂无选中的客户机</p>}
      </div>
    </>
  );
}

function RestorePoints({ points, currentId, pending, online, configuredSuper, onAction }: {
  configuredSuper: string;
  points: Point[];
  currentId: number;
  pending: Pending | null;
  online: boolean;
  onAction: (action: PointAction) => void;
}) {
  const pendingParent = points.find(point => point.id === pending?.parentId);
  const previousOwner = pending && pending.ip !== configuredSuper;

  return (
    <>
      <PageTools action={<button className="button button--primary" disabled={!pending || online || !!previousOwner}
        type="button" onClick={() => pending && onAction({ type: "create", pending })}>
        <Icon name="plus" size={17} />从超管回写创建
      </button>}>
        选定的还原点在下次挂盘时生效
      </PageTools>
      <section className="panel table-panel" aria-labelledby="point-list-title">
        <h2 className="visually-hidden" id="point-list-title">还原点列表</h2>
        <div className="table-scroll">
          <table className="data-table point-table">
            <thead><tr><th scope="col">编号</th><th scope="col">名称</th><th scope="col">父点</th><th scope="col">状态</th><th scope="col">操作</th></tr></thead>
            <tbody>
              {points.map(point => {
                const parent = points.find(candidate => candidate.id === point.parentId);
                return (
                  <tr key={point.id} className={point.id === currentId ? "current-row" : ""}>
                    <td><span className="id-tag">#{point.id}</span></td>
                    <th scope="row" className="point-name">{point.name}</th>
                    <td>{parent ? <span className="point-parent"><Icon name="branch" size={15} /><span className="mono">#{parent.id}</span> {parent.name}</span> : <span className="subtle">无</span>}</td>
                    <td>{point.id === currentId && <span className="health-chip"><i />当前应用</span>}</td>
                    <td>{point.id === currentId ? null :
                      <button className="button button--compact" type="button" onClick={() => onAction({ type: "use", point })}>设为当前</button>}</td>
                  </tr>
                );
              })}
            </tbody>
          </table>
        </div>
      </section>
      <section className="panel pending-panel" aria-labelledby="pending-title">
        <div className="panel-head">
          <div><h2 id="pending-title">超管回写</h2><p>{previousOwner ? "超管已改选，重启服务端将清理这份未发布回写" :
            pending ? (online ? "等待超管卸盘" : "超管已离线") : "暂无待保存的回写"}</p></div>
        </div>
        {pending && <dl className="pending-details">
          <div><dt>超管客户机</dt><dd className="mono">{pending.ip}</dd></div>
          <div><dt>回写父点</dt><dd><span className="mono">#{pending.parentId}</span> {pendingParent?.name}</dd></div>
        </dl>}
      </section>
    </>
  );
}

function ActionDialog({ action, busy, error, onDismiss, onConfirm }: {
  action: ConsoleAction;
  busy: boolean;
  error: string;
  onDismiss: () => void;
  onConfirm: (name: string) => void;
}) {
  const dialog = useRef<HTMLDialogElement>(null);
  const initialControl = useRef<HTMLInputElement>(null);
  const [name, setName] = useState("");
  const creating = action.type === "create";
  const labels = { create: ["从超管回写创建还原点", "确认创建"], use: ["设为当前还原点", "确认切换"],
    super: ["设置超级用户", "确认设置"], stop: ["停止服务端", "确认停止"] };
  const [title, confirmLabel] = labels[action.type];
  const nameError = pointNameError(name);
  const invalidName = creating && (!name || Boolean(nameError));

  useEffect(() => {
    const element = dialog.current;
    if (!element) return;
    element.showModal();
    initialControl.current?.focus();
    return () => element.close();
  }, []);

  function submit(event: FormEvent<HTMLFormElement>) {
    event.preventDefault();
    if (invalidName || busy) return;
    onConfirm(name);
  }

  return (
    <dialog className="action-dialog" ref={dialog} aria-labelledby="action-dialog-title" aria-describedby="action-dialog-description"
      onCancel={event => { event.preventDefault(); onDismiss(); }}>
      <form onSubmit={submit}>
        <div className="dialog-head">
          <h2 id="action-dialog-title">{title}</h2>
          <button className="icon-button" type="button" aria-label="关闭" onClick={onDismiss}><Icon name="close" /></button>
        </div>
        {creating ? (
          <>
            <p id="action-dialog-description" className="dialog-source"><span>回写来源 <b>{action.pending.ip}</b></span><span>父点 <b>#{action.pending.parentId}</b></span></p>
            <label className="field">
              <span>还原点名称</span>
              <input ref={initialControl} value={name} required placeholder="输入还原点名称"
                aria-invalid={Boolean(nameError)} aria-describedby={nameError ? "point-name-error" : undefined}
                onChange={event => setName(event.target.value)} />
              {nameError && <span id="point-name-error" className="field-error" role="alert">{nameError}</span>}
            </label>
          </>
        ) : action.type === "super" ? (
          <p id="action-dialog-description">将 <strong>{action.ip}</strong> 设为唯一超管{action.previous && <>，原配置为 {action.previous}</>}。重启服务端后生效。</p>
        ) : action.type === "stop" ? (
          <p id="action-dialog-description">{action.online ? `当前有 ${action.online} 台客户机挂盘。停止服务端会断开这些连接。` : "当前没有客户机挂盘。"}停止后可以在此重新启动。</p>
        ) : (
          <p id="action-dialog-description">新挂盘将使用 <strong>#{action.point.id} {action.point.name}</strong></p>
        )}
        {action.type === "super" && action.pendingIp && action.pendingIp !== action.ip &&
          <p className="field-error">{action.pendingIp} 有未发布的回写，下次启动服务端时将被清理。需要保留时，请先创建还原点。</p>}
        {action.type === "create" && <div className="dialog-note">创建后自动设为当前点</div>}
        {action.type === "use" && <div className="dialog-note">已连接的客户机继续使用原视图</div>}
        {error && <p className="field-error" role="alert">{error}</p>}
        <div className="dialog-buttons">
          <button className="button" autoFocus={!creating} type="button" onClick={onDismiss}>取消</button>
          <button className="button button--primary" type="submit" disabled={invalidName || busy}>
            {busy ? "正在处理" : confirmLabel}
          </button>
        </div>
      </form>
    </dialog>
  );
}

export default function App() {
  const [previewClosed, setPreviewClosed] = useState(false);
  const [page, setPage] = useState<Page>("overview");
  const { data, history, message, refresh } = useConsole();
  const [selectedId, setSelectedId] = useState<number>();
  const [action, setAction] = useState<(ConsoleAction & { instance: string }) | null>(null);
  const [busy, setBusy] = useState(false);
  const [actionError, setActionError] = useState("");
  const [notice, setNotice] = useState("");
  const [centerOnline, setCenterOnline] = useState<boolean>();
  const workspace = useRef<HTMLElement>(null);
  const lastSettings = useRef(defaultSettings);
  useEffect(() => { if (data) lastSettings.current = data.settings }, [data]);
  const catalog = data?.catalog;
  const current = catalog?.points.find(point => point.id === catalog.currentId);
  useEffect(() => { setAction(null); setSelectedId(undefined) }, [data?.instance]);

  useEffect(() => {
    if (!notice) return;
    const timer = window.setTimeout(() => setNotice(""), 4500);
    return () => window.clearTimeout(timer);
  }, [notice]);

  function openPage(nextPage: Page) {
    if (nextPage === page) return;
    setPage(nextPage);
    workspace.current?.scrollTo({ top: 0 });
  }

  function openClient(id: number) {
    setSelectedId(id);
    openPage("clients");
  }

  function askAction(next: ConsoleAction) {
    if (!data) return;
    setActionError("");
    setAction({ ...next, instance: data.instance });
  }

  async function confirmAction(name: string) {
    if (!action || !api || busy) return;
    setBusy(true);
    setActionError("");
    try {
      const result = await api.command(action.type === "use"
        ? { type: "use", instance: action.instance, id: action.point.id }
        : action.type === "create" ? { type: "create", instance: action.instance, pending: action.pending, name } : action);
      if (!result.ok) throw new Error(result.message);
      setAction(null);
      setNotice(result.value);
    } catch (error) {
      setActionError(error instanceof Error ? error.message : String(error));
    } finally { await refresh(true); setBusy(false); }
  }

  if (previewClosed) return <button className="button preview-reopen" onClick={() => setPreviewClosed(false)}>重新打开控制台</button>;

  return (
    <div className="console-shell">
      <header className="toolbar">
        <div className="brand">
          <span className="brand-icon"><Icon name="layers" size={25} /></span>
          <strong>SharedDiskTest</strong>
          <span className="brand-caption">磁盘控制台</span>
        </div>
        <div className="window-actions">
          <nav className="navigation" aria-label="控制台视图">
            {pages.map(item => (
              <button key={item.id} id={`nav-${item.id}`} type="button" aria-current={item.id === page ? "page" : undefined}
                onClick={() => openPage(item.id)}><Icon name={item.icon} size={16} />{item.label}</button>
            ))}
          </nav>
          <button type="button" className="window-button minimize-console" title="最小化" aria-label="最小化" onClick={() => {
            if (preview) setPreviewClosed(true);
            else void api?.minimize();
          }}><Icon name="minimize" size={15} /></button>
          <button type="button" className="window-button exit-console" title="关闭控制台" aria-label="关闭控制台" onClick={() => {
            if (preview) setPreviewClosed(true);
            else window.close();
          }}><Icon name="close" size={15} /></button>
        </div>
      </header>
      <main className={`workspace workspace--${data ? page : "start"}`} aria-labelledby={`nav-${page}`} ref={workspace}>
        {!data && page === "overview" && (message === "正在连接本机服务端" || message.startsWith(unreadableServer) ? <p className="subtle" role="status">{message}</p>
          : <StartServer initial={lastSettings.current} message={message} refresh={refresh} />)}
        {!data && (page === "clients" || page === "points") && <p className="subtle" role="status">{message}</p>}
        <CenterPage visible={page === "center"} onStatus={setCenterOnline} />
        {data && page === "overview" && <Overview data={data} history={history} current={current} openPage={openPage} openClient={openClient}
          onStop={() => askAction({ type: "stop", online: groupClients(data.clients).length })} />}
        {data?.settings.game && <GameUpdatePanel key={data.instance} snapshot={data} visible={page === "overview"} />}
        {data && page === "clients" && <Clients data={data} selectedId={selectedId} onSelect={setSelectedId} setSuper={askAction} />}
        {data && page === "points" && (catalog ? <RestorePoints points={catalog.points} currentId={catalog.currentId}
          pending={catalog.pending} online={data.clients.some(c => c.ip === catalog.pending?.ip && (!c.exportName || c.exportName === data.server.exportName))}
          configuredSuper={catalog.superIp} onAction={askAction} />
          : <p className="field-error" role="alert">{data.catalogError}</p>)}
      </main>
      <footer className="statusbar">
        <span className={data || message.startsWith(unreadableServer) ? "server-state" : "subtle"}>{data ? <><i />磁盘服务运行中</> :
          message.startsWith(unreadableServer) ? "磁盘服务在线 · 状态不可读" : "磁盘服务未连接"}</span>
        <span className={centerOnline ? "server-state" : "subtle"}>{centerOnline ? <><i />中心在线</> : centerOnline === false ? "中心未连接" : "检测中心中"}</span>
        {data && <><span>服务器 <b>{data.server.ip}</b></span><span>端口 <b>{data.server.port}</b></span></>}
        <span className="demo-label">{preview ? "演示数据" : "本机控制台"}</span>
      </footer>
      <div className={`notice${notice ? " notice--visible" : ""}`} role="status">
        {notice && <><Icon name="check" size={18} /><span>{notice}</span>
          <button className="icon-button" type="button" aria-label="关闭提示" onClick={() => setNotice("")}><Icon name="close" size={15} /></button></>}
      </div>
      {action && <ActionDialog action={action} busy={busy} error={actionError} onDismiss={() => { if (!busy) setAction(null); }} onConfirm={confirmAction} />}
    </div>
  );
}

export { App };
