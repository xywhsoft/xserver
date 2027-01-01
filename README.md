# xs3

**xs 是 xrt 的落地化部署工具。** 它把 xrt 的网络、协议、TLS、并发、数据能力装配成一个由配置文件驱动的可执行程序，并在运行时把 C 脚本编译进进程。xrt 才是主要的那个；xs 只负责部署，不提供框架、不提供治理、不教应用怎么做事。

[反向代理配置与示例](docs/反向代理.md)介绍了如何让现有站点和 Python 服务共用 80 或 443 端口，以及怎样配置独立的 TCP 和 UDP 转发。

xs 接受八种服务类型。每个服务可独立配置，在线重载先准备候选代，提交后由旧代排空已有连接。库按构建参数选用。

| `class` | 脚本与扩展 | 传输 | 在线更新限制 |
|---|---|---|---|
| `http` | 静态站点、脚本、HTTP 与 WebSocket 反代 | HTTP / HTTPS | 同一监听端点仅支持兼容配置 |
| `app` | 与 HTTP 相同，Windows 窗口可选 `webview` | HTTP / HTTPS | 修改窗口配置需重启 |
| `ws` | 每个启用的 host 提供 WsText 或 WsBinary | WS / WSS | 已连接客户端沿用原脚本 |
| `tcp` | 默认 host 脚本或独立 TCP 反代 | TCP / TLS | 已连接客户端沿用原配置 |
| `udp` | 默认 host 脚本或独立 UDP 反代 | UDP | 可交接兼容端点 |
| `xrudp` | 默认 host 脚本和 `xrudp` 扩展 | XRUDP | 保留监听时须满足传输配置交接条件 |
| `mqtt` | 原生服务，需 `xmqtt` 扩展，无脚本 | 仅明文 TCP | 保留监听时不能改变 broker 配置 |
| `custom` | 默认 host 脚本自行装配 | 由应用决定 | 修改、增删需重启 |

维护方向：现阶段冻结功能范围，以代码质量和隐藏缺陷修复为主。优先检查资源所有权、并发与重载生命周期、异常清理、输入边界以及跨平台行为；每个修复先保留复现用例，再补回归测试并独立提交。目录部署与打包部署都纳入基线验证。

- 热重载：独立 controller、提交前 latest-wins ticket、reload-all 一次解析、逐服务持有配置、候选 listener 先 bind 但不接入、host/server/all 均以完整 server generation 原子发布；旧代停止新接入后由终态引用自然排空，协议回调以连接记录和具体流的临时引用抵御同步 Close 重入，`ServiceUnit` 与最终析构交给专用 reaper，无泄漏、无宽限/超时强拆
- 可选库：`build.bat all`（全部可选库）/ `bash build.sh sqlite xtp xllm xsmtp ...`，参数可组合、可去重，邮件协议库自动携带 xmail 基础库；同一扩展清单控制原生编译、VFS 头文件和 TCC 符号导入
- 测试：`test.bat` / `bash test.sh`（正式构建、动态端口冒烟、功能边界、generation 生命周期、明文/TLS reload 矩阵与失败清理）、`tools/func_test.py`（配置失败清理、监听半启动回滚、虚拟主机/静态根、header/chunked 边界、静态发送中断、嵌套 TCC 并发、ticket 环碰撞）、`tools/lifecycle_reload_test.py`（旧 keep-alive、初始化发布屏障、拓扑 lease 与 Root 换代）、`tools/reload_matrix_test.py`（HTTP(S)/TCP(S)/UDP/WS(S) 同端点换代及跨服务 lease 回收）、`tools/pressure_test.py`、`tools/drill.py`；全部使用动态端口和临时配置，压力/演练进程会等待回收，重载破坏样本只操作临时脚本副本。

热换安全边界：绑定端点改变时候选可先 bind，但在拓扑事务提交前拒绝接入；同一端点由稳定 listener 槽位转交给新 generation。所有 Accept 与拓扑写锁线性化，TLS 还把 ClientHello 选中的 generation cookie 带到 Accept，reload-all 不会暴露半新半旧状态。旧连接继续持有旧代，最后一个终态引用归零后自动释放。HTTP 反代完成旧请求后停止复用连接。HTTP、TCP、WS 服务可按需设置 `retire_timeout` 限制旧连接保留时间，默认 0，详见[重载与长连接](docs/反向代理.md#重载与长连接)。协议类型、TLS 形态、backlog、recv_limit 等 listener 固化字段若在同端点改变会明确拒绝并要求重启。`xsReloadHost*` 是指定 host 的管理面入口，内部也重建并发布它所属的完整 server generation，不原地改指针；custom 因裸资源无统一终态 lease，不支持在线卸载。公开 server 查找返回显式 lease，必须 `xsServerRelease`。

TCC 宿主吸收了 xlang（demo6）的成熟经验并推进到**单文件交付**：`res/tcc`（VFS 构建目录）在构建期整体 LZMA 打包进二进制（SDK 头 + 精简 winapi/linux 头 + libtcc1.a + 导入库，7.3MB → 1.0MB），运行时从内置 VFS 读取——**xs 不附带任何磁盘 TCC 环境**。新增内置库 = 放入 `res/tcc` 重新构建。中文路径由 UTF-8 宽字符 IO 全链路保障。

## xs 做什么

1. 按服务类型装配监听器和应用，支持同一进程运行多个服务
2. xrt 环境导入 TCC（脚本直接调用 xrt API）
3. 内置编译可选的扩展库（sqlite、libtcc 等，宏门控），一并导入 TCC
4. 协议初始化能力：除 custom 外，握手、解析、分帧由 xs + xrt 完成
5. 基于配置文件提供服务（`xs.json`，预设字段进结构体，其余全归应用）

## xs 不做什么

- 不做 bus、内置 XTP 服务驱动、管理面、调试面、任何治理；XTP3 协议库作为可选独立库提供，连接由应用管理
- 不做 HTTP 便利封装、路由、session、权限——那是 xadmin 们的事
- 不做沙盒与权限限制——C 语言限制不住，一切对脚本开放
- 宿主协议驱动基于 xrt http core 与 websocket core；应用可通过可选扩展使用完整 xhttp / xws 系列与 xssh。

## 路线定位

xs3 是 C 语言版 xs 的完全重写，也是双轨（C 版 / xlang 版）中先行定性的技术路线：未来 xlang 版将参照 xs3 沉淀的三样东西——**透传契约（回调收 xrt 原生对象）、结构体 ABI + 全开放访问、generation 生命周期**——决定自己的形态。

## 依赖

- [xrt](../xrt)：网络 / 协议 / TLS / 并发 / value / JSON / 模板 / 压缩（锁定版本随发）
- TCC 0.9.28rc：运行时 C 编译器（兼容性已验证，见设计文档附录）

## 构建与可选扩展

Windows（需要 GCC、windres、Python 3.10+）：

```bat
build.bat
build.bat xs sqlite
build.bat xsd sqlite
build.bat xtp
build.bat sqlite xtp
build.bat sqlite xtp xllm
build.bat graphqlite sqlite-vec
build.bat all
```

默认构建正式版 **`xs`**，编译时关闭 XRT 内存调试。把 `xsd` 放在扩展名之前，或加 `--memory-debug`，可构建带分配跟踪、释放隔离队列和故障注入的 **`xsd`**。两种版本可并存。

| 用途 | Windows | Linux |
| --- | --- | --- |
| 正式版 | `build.bat` 生成 `release/xs.exe` 和 `release/xsw.exe` | `bash build.sh` 生成 `release/xs` |
| 内存调试版 | `build.bat xsd` 生成 `release/xsd.exe` 和 `release/xsdw.exe` | `bash build.sh xsd` 生成 `release/xsd` |

`xs --version` 和 `xsd --version` 显示实际开关。主脚本和嵌套 TCC 可用 `#if XS_MEMORY_DEBUG` 判断是否可调用 `xrtMemDebug*`。构建记录中的 `build_options.memory_debug` 标识此选项，发布脚本会拒绝内存调试版。两种版本都可以用 `--debug-symbols` 单独保存符号文件。

Linux 使用相同参数，例如 `bash build.sh sqlite xtp xllm xsmtp`；需要 GCC 与 Python 3.10+。不传参数只包含固定的 xrt/libtcc 等基础能力。扩展参数顺序无关、重复自动去重、名称不区分大小写，未知库名报错退出，不会悄悄生成错误变体。

当前提供 31 个可选扩展，其中 xrt 扩展共 25 个。`build.bat all` 全部启用。单选 `graphqlite` 或 `sqlite-vec` 会自动携带 SQLite，组合构建也只编译一份 SQLite。两者在使用的数据库连接上显式启用。**xruntime 是 xlang 专属扩展，不进入 xs。** 更新 XRT 快照使用 `python tools/sync_xrt.py --source ../xrt`，上游模块清单同时控制源码、SDK、导出及生产依赖。

`build.bat --list-extensions` 查看可选库；`build.bat sqlite xtp --dry-run` 查看实际构建命令。产物默认仍为 `release/xs.exe` 或 `release/xs`，可用 `--output` 指定其他位置。构建中间文件按平台、内存调试开关和库组合隔离到 `.build/`，生成的资源不需要提交到源码目录。

启用后，脚本直接 `#include <sqlite3.h>` / `#include <xtp.h>` / `#include <xllm.h>`，无需再定义 `XTP_IMPLEMENTATION`。脚本可用 `XS_USE_SQLITE`、`XS_USE_XTP`、`XS_USE_XLLM` 判断当前宿主能力，嵌套 `xsCreateTCC()` 环境也一致。

后续库在 [扩展清单](/D:/GIT/xserver/tools/extensions.json) 登记源码、头文件、宏和符号清单，不需要修改两个平台的构建脚本或 TCC 宿主分支。参见[可选扩展库说明](/D:/GIT/xserver/docs/可选扩展库.md)。

## 生产运行

- 显式传入相对配置路径时，xs 从启动命令所在的工作目录定位配置文件。例如运行 `xs site/xs.json` 时，脚本与静态目录等相对路径以 `site` 为基准，热重载沿用同一份配置路径。未传配置路径时，xs 优先读取可执行文件旁的 `xs.json`，缺失时再读内置站点包。

- 如需异常退出后自动拉起，可在 `xs.json` 根级加入 `"guard": {"enabled": true}`，启动命令不变。默认关闭。启用后由前台 xs 守卫一个业务子进程，可按服务名选做协议探测。重启会影响该实例的所有服务。配置、取证和部署示例见[守卫模式](docs/守卫模式.md)。
- 先等应用就绪再导流。示例站点的 `GET /ready` 应返回 200 和 `ready`。仅能连通端口时，监听器可能仍在等待所有服务初始化。
- HTTP、TCP、WS 及其 TLS 连接在热重载后仍使用原代的 `idle_timeout`，默认 120000 毫秒，显式 0 关闭。HTTP 接管后的空闲策略由脚本负责。停机覆盖所有代，普通流先排空发送队列，约 5 秒后中止未结束的传输。宿主继续等终态回调和外借引用释放。
- HTTP 和 app 可在服务上设置 `header_timeout`、`body_timeout`、`send_timeout`，单位毫秒，默认 0 关闭。请求头和请求体分别从第一次发现数据不完整时计时，持续补发少量数据不会续期。发送队列有积压且实际写出字节数不变才计发送停滞时间。超时会中止传输。空闲 keep-alive 不计入请求头时间，接管后由应用负责。
- 示例脚本的 `/reload-*` 等路径用于本地验证，生产应用请使用自己的入口。`/reload-status/<id>` 返回结果和 `message` 提示。启动日志不输出 Custom 内容。JSON 语法错误在解析器提供位置时显示文件、行、列，字段错误按字段或服务名提示。

进程级配置写在根对象 `engine` 中。上限跨服务和新旧代生效，修改需重启。

| 字段 | 含义 | 未配置或填 0 |
|---|---|---|
| `stream_limit` | HTTP、app、TCP、WS 及其 TLS 连接总数 | 不额外限制 |
| `stream_buffer_limit` | 上述连接接入时按 TCP 接收上限与发送队列上限之和预留的字节数 | 不额外限制 |
| `http_body_limit` | HTTP、app 及 HTTPS 正在接收或处理的请求体总字节数，含分块编码开销 | 不额外限制 |
| `idle_trim_bytes` | Linux glibc 2.33+ 空闲回收所需的最少堆空闲字节数 | 不主动回收 |
| `ws_memory_limit` | WS 消息累积缓冲总字节数 | 不额外限制 |
| `retired_limit` | 允许同时等待回收的服务代数，含本次将替换或删除的服务 | 使用构建默认值，通常为 128 |

例如，默认收发上限各 1 MiB，设置 `stream_buffer_limit` 为 1073741824 最多允许 512 条此类连接。预留只做准入记账，不会立即分配这部分内存。脚本、TLS、协议记录、VFS 等还会占用内存。按压测结果设置总量，并为新代接入预留空间。单代限制仍有效，详见[资源策略](docs/设计.md#b1-资源策略)。

上传业务可同时设置 `engine.http_body_limit` 和服务的 `body_timeout`。例如 `http_body_limit` 为 67108864 时，最多同时预留 64 条声明为 1 MiB 的定长正文。分块请求逐次记账，包含分块格式和尾部字段。总量不足时尝试回 503 并关闭连接，无正文请求仍可处理。持续发送数据的客户端可能先看到连接重置。单请求超过服务限制仍回 413。该预算和收发预算分别校验，有重叠，不能相加估算 RSS。

仅当突发流量后长期空闲、需要归还堆页时，再考虑 `idle_trim_bytes`。主线程采样到受管流和退役代持续归零 30 秒，且没有正在执行的重载，才检查 glibc 空闲量。每段空闲最多尝试一次，间隔至少 60 秒。回收可能带来短暂停顿与后续缺页，无法清空 XRT 对象池。在其他平台配置非零值会报错。

可用下列命令在本机临时端口复测。混合负载同时运行 HTTP、TCP、UDP 和 WS。长稳测试会保留旧代连接并连续重载，输出进程内存、句柄数及最终回收结果。

```sh
python tools/test_http_limits.py --exe release/xs.exe
python tools/pressure_test.py 30 --mixed --threads 2 --exe release/xs.exe
python tools/soak_streams.py --connections 1000 --seconds 21600 --exe release/xs.exe
```

## 单文件发布（站点 VFS）

把 `xs.json` 与整个站点（wwwroot、C 源码、TLS 证书）打成一个 LZMA 归档**追加**到 xs 末尾，得到一个可直接部署的单文件 exe：

```bat
release\\xs.exe pack <站点目录> -o app.exe    # 站点目录须含 xs.json；基底 = 当前 xs
app.exe                                      # 无参启动，磁盘文件优先，缺失时从包内读取
```

- 压缩：逐条 LZMA（无收益自动 STORE）；`xs pack --list app.exe` 查看条目清单
- **磁盘优先**：冷启动和重载都优先读取 exe 旁的 `xs.json`，以及同路径的脚本、静态资源与证书。删除覆盖文件后恢复包内版本。磁盘配置存在但读取或解析失败时，启动报错，重载保留当前服务。升级已有部署前请检查 exe 旁是否留有旧配置。
- 打包站点允许静态目录在磁盘上缺失。若同名普通文件占用目录位置、访问被拒绝或内存不足，启动报错，重载保留当前服务。
- `xs pack --extract app.exe -d out/` 解包取证；`xs pack --strip` 还原未打包二进制
- `xs --no-vfs` 忽略应用包强制目录模式（调试用）
- 归档索引在启动时装载，内容首次读取后常驻。打包按全部文件的原始字节数检查缓存容量，默认 256 MiB。超限时保留原输出并指出文件。大资源可放在磁盘，或调高构建参数 `--cflag=-DXS_VFS_CACHE_BYTES_LIMIT=536870912`。

格式与设计细节见 [docs/站点VFS设计.md](docs/站点VFS设计.md)；端到端测试 `python tools/test_site_vfs.py`，覆盖打包往返、多个 host 共用包内 C 脚本、空文件、静态服务及磁盘覆盖。`python tools/test_packed_reload.py --exe release/xs.exe` 覆盖包内配置与源码快照、host/server/all 重载、磁盘覆盖及失败回滚。两者均使用动态端口与临时站点，并纳入 `test.bat` / `test.sh` 基线。

## 宿主质量检查

`python tools/check_quality.py` 运行自有源码告警、输入/分配失败/并发边界及 SDK ABI 检查。对已构建候选使用 `python tools/check_quality.py --exe PATH`，会验证构建摘要并追加脚本、热重载、资源预算、协议与归档回归。Linux 可加 `--sanitize` 检查原生夹具；报告默认写入 `.build/quality-report.json`。

资源默认值、SDK 所有权和线程契约见 [设计附录 B](docs/设计.md#附录-b宿主边界与质量检查2026-10-25)。预算可通过构建参数 `--cflag=-DXS_...=...` 调整，选项会记录在 `.build.json` 中。

## 开源许可

本项目自有代码以 MIT 授权（见 [LICENSE](/D:/GIT/xserver/LICENSE)）。仓库捆绑的第三方组件各自保留原许可：

| 组件 | 位置 | 许可 |
| --- | --- | --- |
| Tiny C Compiler（mob 快照 + 本地 VFS/UTF-8 IO 修改） | `tcc/` | LGPL-2.1-or-later，全文见 `tcc/COPYING`，修改清单见 `tcc/README.md` |
| LZMA SDK（Igor Pavlov） | `tcc/LzmaDec.c` 等 | 公有领域 |
| SQLite | `lib/sqlite3.c` | 公有领域 |
| MD4C（Martin Mitáš） | `lib/md4c/` | MIT |

TCC 以静态链接编入单一二进制。按 LGPL-2.1 要求，发布二进制时须让接收方能够用修改版 TCC 重新链接出完整程序——本仓库公开全部源码与构建脚本（`build.bat` / `build.sh`），即满足该要求；修改过的 TCC 部分保持 LGPL 并随源码提供。项目自有代码与用户脚本的许可均不受 TCC 许可影响。

XTP3 的运行示例、借用规则和迁移说明见 [XTP3 扩展库](docs/XTP3扩展库.md)；不保留 XTP1/2 的头文件、符号或线路兼容。
