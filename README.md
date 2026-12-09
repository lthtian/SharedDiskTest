# SharedDiskTest · 共享游戏盘与客户机回写实验

两台 Windows 客户机请求同一个导出 `F`。服务端以只读方式打开宿主机 `F:`，按 TCP 源 IP 分配各自的回写文件。第一阶段的设计见[研究阶段路线与目标](研究阶段路线与目标.md)。

## 用 Visual Studio 打开

双击 [SharedDiskTest.sln](SharedDiskTest.sln)，选择 **Debug | x64**，按 **Ctrl+Shift+B** 生成解决方案。本机使用 Visual Studio 2017 Community 15.9、C++17 和 Windows SDK 10.0.19041.0。

| VS 项目 | 生成的程序 | 适合在哪里下断点 |
|---|---|---|
| Server | `mini-server.exe` | [NbdSession](src/Server/nbd_server.cpp) 调度连接请求，[VolumeIo](src/Server/disk_port.cpp) 推进每笔磁盘读写 |
| Client | `mini-client.exe` | [设备完成处理](src/Client/mapping_io.cpp) 接收驱动请求，[异步分派](src/Client/async_dispatch.hpp) 决定哪些扇区走本地回写或网络 |
| Driver | `wnbd.sys` | [SCSI 命令分派](src/Driver/driver/io_opcode.h) 和 [向客户端交付 I/O](src/Driver/driver/wnbd_dispatch.c) |
| IoTests | `io-test.exe` | [GoogleTest 回环测试](tests/volume_test.cpp) 通过 TCP 验证两个源 IP 各自读回的字节 |

可执行文件位于 `out\x64\Debug\` 或 `out\x64\Release\`。需要复制到实验 VM 时可使用 Release 构建。驱动工程通过 MSBuild 编译 Storport miniport，与客户端共用 WNBD 0.7.0 的接口头。每个配置的 `Driver\` 子目录包含 `wnbd.sys`、`wnbd.inf` 和调试符号。

## 服务端桌面控制台

双击 `ui_electorn\out\SharedDiskConsole\SharedDiskConsole.exe` 并确认 Windows 管理员权限提示。「服务端总览」可启动服务端。默认监听 `192.168.234.1:11809`，镜像盘为 `F:`，游戏盘为 `G:`，回写盘为 `D:`，共享缓存为 256 MiB，填 0 可关闭。游戏更新中心默认使用 `192.168.234.1:11810`，可按需取消配置。控制台每秒读取服务端快照。关闭窗口后后台继续运行。可在总览选择「停止服务端」正常结束服务。若有多个实例，用 `SharedDiskConsole.exe --server=192.168.234.1:11809` 选择实例。

- 服务端总览展示本次运行累计和读写速率。趋势从控制台连接时开始采样，可查看最近 30 秒、1 分钟或 10 分钟，尚未采集的区间留空。
- 客户机页按 IP 列出在线客户机，各盘分别显示挂载状态、服务端观测和客户机上报。服务端 P95 使用最近十个完整秒，客户机 P95 使用该连接上报的累计样本。
- 客户机详情中的「设为超管」沿用 `set-super-ip`。每个导出配置只有一个超管 IP，重启服务端后采用新配置。人形图标表示本次运行已生效的超管，电脑图标表示普通客户机。改选后到重启前，详情另行显示待生效状态。需要保留原超管的修改时，请先卸盘并发布还原点。
- 还原点页读取此实例回写盘中的 `kimage_test\restore_points.json`。切换和创建调用已有的 `points use` 和 `points create` 命令，以当前控制台用户权限执行。超管卸盘并留下待发布回写后即可建点。
- 「中心服务」可以启动或停止本机中心，并从发布库选已有游戏。首次发布时选「新增游戏」，填写游戏 ID、版本号和源目录。已有游戏的新版本沿用登记的目标目录。发布完成后，可在「服务端总览」的「游戏盘更新」提交更新并查看已应用版本和下载量。

前端源码位于 `ui_electorn`。在此目录执行 `npm ci` 后，可用 `npm run dev` 开发或 `npm run build` 后用 `npm start` 启动。生成可分发目录时，先编译 **Server 和 Center Release x64**，再运行 `npm run pack`，复制整个 `out\SharedDiskConsole` 文件夹。浏览器打开 `preview.html` 可查看演示数据。

IoTests 从相邻目录 `..\Dependencies\googletest-1.14.0` 读取 GoogleTest 头文件和 x64 v141 静态库。可通过 MSBuild 属性 `GoogleTestRoot` 和 `GoogleTestLibDir` 指定其他位置。Debug 和 Release 库分别匹配 `/MDd` 和 `/MD`。

## 虚拟磁盘驱动

Driver 项目使用 x64 WDK 内核头文件和库，默认从 Windows Kits 10 目录读取 10.0.26100.0。使用独立工具目录时，可在 `src/Driver/Driver.local.props` 的 MSBuild PropertyGroup 中指定 `KernelKitRoot`（含 Include 和 Lib 的目录）、`KernelKitVersion` 和 `LinkToolPath`（兼容该 WDK 的 x64 link.exe 所在目录）。本机沿用已有实验的 WDK 和链接器位置。

驱动把块读、块写和刷新请求交给客户端，自己响应 Windows 枚举和容量查询。建盘时若请求 TRIM/UNMAP 或 SCSI 持久预留，会返回不支持。客户端的 `unmap F` 仍通过设备移除流程卸盘。生成物为未签名的开发版本，在测试 VM 加载前须准备测试签名驱动包。

宿主机可运行 `out\x64\Debug\io-test.exe --gtest_filter=DriverOpcode.*` 检查驱动使用的 SCSI 命令分派。驱动安装、磁盘枚举和实际挂盘读写需要在客户机 VM 验证。

## 双盘运行方式

宿主机使用 `F:` 作为镜像盘、`G:` 作为游戏盘，两个卷共用 `D:\kimage_test` 中的回写存储。在管理员终端启动一次服务端。

```cmd
.\out\x64\Release\mini-server.exe 192.168.234.1 11809 --image F: --game G: --writeback D:
```

客户机在管理员终端启动一次客户端。Windows 自动分配两个盘符。`unmap image` 和 `unmap game` 分别卸载对应的盘。使用 Windows 服务时，服务的启动命令采用 `service 192.168.234.1 11809 image game`。

```cmd
mini-client.exe map 192.168.234.1 11809 image game
```

双盘启动时，`--local-writeback-mib` 指定游戏盘的本地回写额度，`--image-local-writeback-mib` 指定镜像盘的额度，单位均为 MiB，省略时默认为 0。普通客户机可在 `map` 或 `service` 命令末尾追加 `--image-local-writeback-mib 128 --local-writeback-mib 64`。超管建点时把镜像盘额度保持为 0，让镜像盘的修改发往服务端。`set-super-ip` 和 `points` 管理镜像盘。

## 游戏盘文件更新

服务端将同一文件的连续缺块合并请求，每次最多 32 块（1 MiB），收到后仍按 32 KiB 逐块校验。启用批量更新时同时使用新版 Center 和 Server。

中心的软件源目录为 `D:\ksource_test`，发布库单独存放在 `D:\ksource_test_published`。首次发布某个软件时，输入必须是源目录下的直接子目录，中心将它的名称登记为游戏卷上的目标目录。后续版本可以从其他解压目录发布，并沿用已登记的目标。先构建解决方案中的 Center 和 Server 项目。

```powershell
.\out\x64\Release\mini-center.exe serve 192.168.234.1 11810
.\out\x64\Release\mini-center.exe publish pvz-hybrid 0.32.1 --from "D:\ksource_test\植物大战僵尸杂交版"
```

在管理员终端启动双盘服务端。更新时根据中心登记的目录名计算目标路径。

```powershell
.\out\x64\Release\mini-server.exe 192.168.234.1 11809 --image F: --game G: --writeback D: --center 192.168.234.1 11810
.\out\x64\Release\mini-server.exe update pvz-hybrid
```

更新命令在另一个本地终端运行，等待常驻进程返回结果。服务端监听地址或端口有变化时，追加 `update <软件ID> <服务端IPv4> <端口>` 对应的两个参数。中心可继续运行，后续发布新版时换版本号和源目录。目标目录为 `G:\植物大战僵尸杂交版`，任务和已应用清单保存在回写盘的 `kimage_test\game_updates` 中。失败后重发同一更新命令会继续处理原目标版本。

## 第一阶段运行方式

**宿主机。** 在管理员命令提示符（CMD）中进入项目目录，启动服务端。以下示例使用测试网卡 `192.168.234.1`、源卷 `F:` 和回写盘 `D:`。端口 `11809` 可与旧实验使用的 `10809` 并存。真实卷模式要求源卷采用 512 字节逻辑扇区，回写盘支持稀疏文件。实验期间让基础卷的内容保持稳定。

```cmd
.\out\x64\Release\mini-server.exe 192.168.234.1 11809 --source F: --writeback D:
```

每个客户机 IP 同时可挂载一次该导出。服务端在 `D:\kimage_test\` 下按 `<客户机IP>_F` 创建文件对。虚拟盘前 1 MiB 包含合成的 MBR，因此虚拟盘偏移 1 MiB 对应源卷偏移 0。

| 文件 | 格式 |
| --- | --- |
| `.rpd` | Windows 稀疏文件。写入位置等于虚拟盘字节偏移。 |
| `.rpi` | 自文件开头依次存放区间，每条 16 字节，由两个小端 `uint64` 表示起点和排他终点。区间按起点递增，重叠或相邻的区间合并。空文件表示读取完全沿用挂盘时绑定的还原点或基础盘。 |

**两台客户机。** 在每台已安装 WNBD 驱动的 VM 上，将 Release 版 `mini-client.exe` 放到固定目录。以管理员身份打开命令提示符（CMD），进入该目录后执行下面两行。第一行注册服务并设置开机自启，第二行立即启动服务。

```cmd
sc.exe create SharedDiskTestClient binPath= "\"%CD%\mini-client.exe\" service 192.168.234.1 11809 F" start= auto
sc.exe start SharedDiskTestClient
```

普通客户机收到 Windows 关机或重启预通知后，停止转发新的磁盘请求。客户端先收齐在途请求的回复，再通过同一条连接发送 `FINISH_SESSION`（`0xf101`）。服务端随即删除该 IP 与源卷的两个回写文件并应答，日志记录 `reason=clean_finish writeback=deleted`。客户端随后断开本地 WNBD 映射。预通知之后到达的磁盘请求在本地按设备已断开处理。

普通客户机手动卸盘、停止服务或 TCP 连接中断时，服务端在该会话的在途磁盘 I/O 收尾后自动删除其 `.rpi` 和 `.rpd`。同一 IP 重新挂盘时使用配置中此时选定的还原点。超管的临时回写继续保留，供重新挂盘或离线建点。

前台调试可运行 `mini-client.exe map 192.168.234.1 11809 F`。配合另一个管理员终端执行 `mini-client.exe unmap F` 进行普通卸载。测试 Windows 关机清理请使用上面的服务模式。

## 第三阶段普通客户机本地回写

在客户机的挂盘命令末尾加上 `--local-writeback-mib N` 即可启用。服务模式也接受相同参数，写在服务的 `binPath` 中。省略参数或填 `0` 会沿用第一阶段的服务端回写。

```cmd
mini-client.exe map 192.168.234.1 11809 F --local-writeback-mib 64
```

示例中的 64 MiB 按不同扇区的有效数据计量，索引开销另计。每次挂盘按需分配内存，已有扇区可反复覆盖。额度用尽后，新增扇区写入服务端该客户机的私有回写。读取时先取本地修改，剩余区间由服务端补齐。

磁盘级 `FLUSH` 只刷新服务端已收到的写入，本地修改保留到当前映射结束。服务模式下正常关机或重启会通过 `FINISH_SESSION` 清理服务端回写。要在 VM 验证显式 FUA（强制持久化写入）的拒绝行为，需要加载本版本的已签名驱动。旧版本会在交付写请求前清除 FUA 标志。

## 第四阶段服务端与客户端 IOCP

- 网络端口接收 `AcceptEx`、`WSARecv` 和 `WSASend` 的完成通知。每条连接按完整报文解析，提交 A1 的磁盘读后立即接收 A2。
- 磁盘端口处理基础卷和回写文件的重叠读写。同一连接的连续读允许同时在途。写、刷盘和结束会话等前序磁盘操作完成后独占该视图，再放行后续请求。同步刷盘在后台线程执行。
- 服务端每条连接最多保留 8 笔已接收、尚未发完回复的请求。每个完整回复携带对应的 NBD 请求编号。
- 客户端每个映射盘使用一条 TCP 连接、一个完成端口和 8 个请求槽位。取请求线程按序提交 `FETCH_REQ`，完成线程处理设备与网络通知。A1 等待回复期间可以发出 A2，收到回复后按 NBD 编号找回缓冲区，再用原 `RequestHandle` 向驱动提交 `SEND_RSP`。本地回写仍等远端区间成功后才提交本地修改。

## 第五阶段服务端磁盘缓存

服务端默认启用 **256 MiB** 缓存，按所有节点保存的数据字节数计量。启动时可在 `--writeback D:` 后追加 `--cache-mib N` 调整上限，指定 `--cache-mib 0` 可关闭缓存。启动日志的 `cache_limit_bytes` 显示生效值。

服务端按区间先查私有回写，再查挂盘时绑定的还原点，最后回退到基础卷。基础卷和已保存还原点的读取共用一条 LRU，各客户机可以复用同一来源的相同区间。普通客户机和超管的私有回写直接读写各自的文件。超管修改保存为还原点后，客户机首次读到该点的区间时才填充缓存。超过上限时从链尾释放冷节点，同一来源的相邻区间可合并至 1 MiB。

服务端总览按字节计算共享读命中率，分母为基础卷与已保存还原点的成功读取量之和。私有回写读取量单列，合成盘头和客户机本地 RAM 读取均排除在该命中率之外。

## 第六阶段超级用户与还原点

在宿主机的服务端程序目录执行管理命令。以下用 `172.16.96.47` 作为超管客户机的源 IP。管理命令默认读写 `D:\kimage_test`。若服务端指定其他回写盘，管理命令末尾也应带上同一组 `--writeback 盘符:` 参数。

```cmd
mini-server set-super-ip 172.16.96.47
mini-server points list
mini-server 172.16.96.46 11809 --source F: --writeback D:
```

将监听 IP 换成客户机可达的宿主机地址。超管客户机按原方式挂盘，本地回写容量使用默认值 `0`。首次写入时服务端为该 IP 记录父点，正常关机和异常断线都会保留服务端已接收的修改。

超管卸盘并保持离线后，在宿主机另一个终端建点。其他普通客户机可以继续使用原视图。

```cmd
mini-server points create 172.16.96.47 "安装工具"
mini-server points list
```

建点成功后，新点自动成为当前点。用 `mini-server points use 2` 可改选点 2，用 `mini-server points use 0` 可选回基础盘。服务端每次新挂盘时读取一次当前点。已挂盘的普通客户机继续使用原视图，卸盘再挂即可看到新选的点。

超管有未发布的临时回写时，重新挂盘仍沿用这份回写的原父点。更换超管 IP 后，下次启动服务端时生效，并清理原超管未发布的回写。

每个点的 `.rpd/.rpi` 只保存本次增量，`.rpv` 保存沿父点链合并后的来源区间。读请求先查私有回写，再查已绑定点的 `.rpv`，空缺从基础盘读取。可以在 `Exports::openView` 跟踪挂盘，在 `VolumeIo::readNext` 跟踪来源选择，在 `RestoreCatalog::create` 跟踪建点。

在解决方案目录执行 `out\x64\Debug\io-test.exe --gtest_filter=Restore*` 可运行还原点专项用例。它们使用临时目录和模拟源卷，其中的挂盘用例直接走服务端导出和磁盘 IOCP。

## 日志

服务端进程内可调用 `NbdServer::statistics() const` 读取一份线程安全的快照。`total` 是所有挂盘连接的服务端累计，`clients` 是客户机已上报的累计，`connections` 按连接列出这两组观测值及 IP、端口、导出名。`statistics(id)` 可单独查询一条在线连接。重连分配新 ID，历史请求继续计入服务端总体。

默认汇总模式下在 `mini-server.log` 搜索 `[Server.Stats]`。`scope=server` 看总体，`scope=connection` 看单条挂盘。每秒采样，有活动或在途请求时输出；断开时输出连接小结。

- `read_Bps`、`write_Bps` 和 IOPS 取最近一个完整秒内成功回复的磁盘有效载荷及请求数。`in_flight` 从完整请求入队计到回包发送完成，`queued` 是其中等待磁盘调度的数量。
- 服务端延迟从收齐请求头计到发完回复。快照提供读、写、刷盘各自的 P50、P95、最大值和样本数，覆盖累计和最近十个完整秒。分位数由直方图估计，单位为微秒。
- 客户机以整笔 WNBD 请求计数，耗时包含客户端排队、本地处理及本笔所有远端请求，计至准备向驱动回包。新版客户机约每秒通过挂盘连接发送一批增量，有本地 RAM 读写也会上报。客户机窗口按服务端收报时间归集，异常断线可能遗漏最后一批。`client_reports=0` 表示尚无上报。

服务端和前台客户端把同一条日志写入控制台和 `%APPDATA%\SharedDiskTest` 下的 `mini-server.log` 或 `mini-client.log`。客户端以 Windows 服务运行时，日志写入该客户机的 `%ProgramData%\SharedDiskTest\mini-client.log`，服务错误也可在应用程序事件日志里查看。日志使用 UTF-8，启动后追加写入。

每行以 `[本地时间，精确到毫秒] [模块]` 开头。服务端默认按客户机连接和正文首词汇总成功的 `READ` 和 `WRITE`。从本窗口第一笔读写开始累计约一秒，分别输出发生过的操作。读汇总区分基础盘、已保存还原点、私有回写和合成盘头。其中 `cache_hit_bytes` 为服务端缓存返回的字节数，已计入相应的基础盘或还原点来源。写汇总区分新增、覆盖和索引合并，连接结束时会输出尚未汇总的请求。刷盘仅在失败时输出错误。

客户端默认也按挂盘每约一秒输出 `[Client.IO]` 汇总。READ、WRITE 分别累计成功请求数、总字节数、本地回写字节数和远端字节数，卸盘时输出最后一个窗口。同一笔驱动请求即使拆成多个网络区间也只计一次。两端均可将进程环境变量 `SHAREDDISKTEST_LOG_IO` 设为 `1` 查看逐请求明细，设为 `0` 关闭成功 I/O 日志。启动、挂盘、清理和错误会即时记录。

在客户机的 `mini-client.log` 中搜索 `[Client.LocalWriteback]` 可查看本地回写容量、错误及详细模式下的逐笔读写。成功写入的明细还报告当前映射的已用额度和分组数。

```text
[Client.LocalWriteback] WRITE handle=42 lba=2048 sectors=5 local_bytes=1024 remote_bytes=1536 result=OK used_bytes=1024 groups=1
```

这笔写从 LBA 2048 开始，2 个扇区保存在本地，另 3 个写到服务端。纯本地写可通过 `WRITE` 和 `remote_bytes=0` 定位。失败的请求记录错误码或异常详情。

## 本机回归与调试

生成后，在解决方案所在目录运行 GoogleTest。测试在临时目录生成回写文件，从内存读取基础盘数据，通过本机 TCP 连接跑实际的 NBD 读写。

```cmd
.\out\x64\Debug\io-test.exe
```

**跟一次区间合并。** 将 IoTests 设为启动项目，给 `VolumeIo::prepareWrite()` 和 `VolumeIo::indexFinished()` 设断点，在项目的调试参数里填 `--gtest_filter=VolumeTest.MergesIntervalsAndReadsMixedRanges`，按 F5。

**核对日志。** `tests\smoke.ps1` 会跑 GoogleTest，并检查详细日志、I/O 汇总及启动参数校验。可以从 CMD 启动。

```cmd
powershell.exe -NoProfile -ExecutionPolicy RemoteSigned -File tests\smoke.ps1 -Configuration Debug
```

**联调两台虚拟机。** 以管理员权限启动 Visual Studio，将 Server 设为启动项目。命令参数使用上面的真实卷示例，监听地址选择两台 VM 能访问的宿主机 IPv4 地址。

## 来源

本目录从已有 MiniWnbd 实验整理出独立的服务端、用户态客户端和测试，可单独复制和构建。WNBD 接口头及随附许可保存在 [third_party/wnbd](third_party/wnbd)。源码沿用原实验的 [LGPL 2.1 许可](third_party/wnbd/LICENSE)。[上游 WNBD 0.7.0](https://github.com/cloudbase/wnbd/tree/20e029d04df111a1a4ef12e98130a73491dee6d4)
