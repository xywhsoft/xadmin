# xs/xrt 接口与运行时

Windows x64 运行时基于 XServer 1.0.0 `0617cbf9` 和该提交锁定的 XRT 2.1.0 `6c39a9ab`。生产版 `xs.exe` 保留原有 20 个扩展，`--version` 输出 `XRT memory debug: off`。运行时校验会拒绝将内存调试版 `xsd` 作为正式版打包。构建时 Git 的短提交号长度可能变化，打包时按 7 至 40 位校验其与锁定提交的前缀是否一致，并逐字比对完整版本输出。完整提交号、扩展清单和校验值见 [运行时锁](../tools/xs-runtime.lock.json)。

从 `92f9bb77` 升级时，`xllm-session` 新增 `xllmCompactionRetainedTokens`。自定义插件若使用 `xwork`，请注意 `uModelRetries` 现在按每次模型生成分别计算普通重试次数，原先由整次运行共享。xAdmin 内置业务和插件未使用这两项接口。

从 `2191819` 升级时，XRT 核心声明和 xs 宿主接口保持不变。`xllm-session` 升到 4.0.0，ABI 从 2 升到 7，持久化格式从 4 升到 7。`xwork` 的 ABI 从 10 升到 25。仓库内的业务和插件没有调用这两个扩展。自行接入它们的插件需按新头文件复核调用和存档兼容性，尤其是已移除的 `xllmSessionSend`、`xllmSessionRunWithTools` 等接口。xAdmin 的登录会话不使用该存档格式。

安装向导、业务初始化、会话清理和宿主重载都使用只读的 `const XS_HostInfo*`。只有所属脚本的回调可以为该宿主调用 `xsTimerAfter`。正常启动时，xs 在 `ServiceInit` 期间登记定时器，待服务发布后投递。首次安装时，向导在当前请求回调中登记。会话清理每五分钟执行一次，由回调自行续订。

热重载时，`ServiceSwap` 和 `xsSwapTake` 按数据库目录交接调度器首次启动时间。旧宿主负责写回已领取任务的结果。新宿主沿用原来的逾期判断时间，只在进程重启或切换数据库目录时恢复中断任务。首次从缺少交接接口的版本升级时，请先等在途任务结束再重载。此机制仅适用于同一 XS 进程内的宿主交接。

邮件队列按批次读取 `mail_queue_concurrency`（默认 5，范围 1–32）。任务按编号领取，并发投递时完成顺序可能不同。需要串行投递时设为 1。发送速率仍按扫描间隔折算为批量上限。首次从旧版升级前请等在途邮件投递结束。之后热重载时，新宿主会等待旧批次写回结果并释放 `data/db/mail-queue.lock` 的独占锁。XS 需要能在数据库目录创建并锁定该文件，失败时队列会推迟领取并重试。空文件可以保留，运行期间请勿删除或替换。

同步 HTTP 响应失败时，请求入口返回 `XS_HTTP_ERROR`，由 xs 关闭连接并停止处理后续流水线请求。异步路由仍以 `XS_TAKEOVER` 交接连接，使用各自的发送截止时间并负责关闭。

插件编译从站点根目录加载 `plugin_sdk` 和 `include`，XS 可执行文件可以单独放置。插件的 `XAdminHostContext.exe_path` 和 C 计划任务都用 `xrtPathExecutable()` 定位当前 XS，`app_path` 仍指向站点根目录。C 任务通过 `dev_inc` 读取站点 SDK，每次运行用独立的日志 ID 命名临时文件，旧版遗留的 `data/sched/cache/value_util.h` 可以保留。

C 任务的 `TaskInfo` 包含调度与执行类型、重叠策略、工作目录以及本次运行的源码、配置和参数文件路径。显式设置的 `workDir` 同时用于子进程和 `TaskInfo.work_dir`。留空时 C 任务沿用站点目录，Shell 任务沿用站点下的 `data/sched` 目录。升级时请确认已配置的工作目录存在。

计划任务通过 `xrtProcessRun` 并发读取标准输出和标准错误。每路日志保留前 16 MiB（当前 XRT 的默认上限），超出部分继续读取并丢弃。进程正常退出时，截断提示写入运行记录的 `message` 字段。任务超时时优先记录超时原因。

Linux 上选择 `bash` 的任务由 Bash 执行，其余 Shell 任务沿用 `sh`。运行服务的用户需要能从 `PATH` 中找到相应解释器。后台创建的 Shell 示例在 Linux 上使用 `sh`，在 Windows 上使用 `cmd`。

XRT 的 `xtime` 和 `xrtNow()` 使用公元 UTC 毫秒。内容主表的基础时间列直接使用该值，宿主主库等已有 Unix 微秒契约在各自边界做换算。JWT、会话过期和验证码的协议字段使用 Unix 秒。

`include/xadmin/time.h` 提供显式转换。`XAdmin_UnixNowUs()` 用于持久记录和已有业务时间计算，`XAdmin_TimeFromUnixUs()` 用于旧记录的日期显示。xrt 日期格式化和本地日期 API 接收原生 `xtime`。腾讯短信签名的 timestamp 用 `xrtTimeUnix()` 转成 Unix 秒。文件元数据同样使用原生 `xtime`。文件列表按业务单位换算，HTTP `Last-Modified` 直接格式化为 GMT。

HTTP、TLS、异步回复和 SMTP 在一项操作内共享单调截止预算，每次底层调用传入剩余毫秒。已删除所有旧 `xdeadline`/`WaitUntil` 调用，计划任务条件等待和后台休眠也改为毫秒。WebSocket 的活跃判断使用单调时钟，不受系统日期校正影响。

插件 SDK 公开同一个时间头。原生和兼容引擎共享 `content_item`，用 `xrtNow()` 写入基础时间列。升级后的插件在启动事务内把旧 Unix 微秒记录除以 1000 并加上 XRT 的 Unix 纪元偏移。v1 的本地日历秒按旧纪元及部署时区还原为 XRT 毫秒。能力包自有表按各自的时间契约读写。

## 随包插件适配

插件 ABI v4 保留原有 `XAdmin_RegisterMenu` 和 `XAdminMenuDecl`。菜单行号超过 `INT_MAX` 时，旧接口仍可在 `out_menu_id` 为空时注册，要求返回 `int` ID 则失败并回滚。`XAdmin_RegisterMenu64` 的第三个参数显式传入父 ID，顶层传 0。两个接口都拒绝负数父 ID。

原生能力包使用 `Content_RegisterPackMenu` 挂到当前模型分组。旧的 `Content_PackMenuParent` 在分组 ID 超出 `int` 范围时返回 -1。兼容引擎生成的菜单也已使用 64 位接口。已有模型如需支持大 ID 分组，须在更新宿主后重新生成插件。

`comment-system` 和 `firewall` 已迁移到 ABI v4 的请求接口和 XRT 的 `xvalue*`。管理页面已自动处理 CSRF 令牌。自行调用管理接口的客户端需要先在同一管理员会话下读取下表中的字段，再把值作为 `X-CSRF-Token` 请求头随同源 POST 发出。

| 插件 | 获取令牌的 GET 请求 | JSON 字段 | 需要令牌的操作 |
| --- | --- | --- | --- |
| 评论 | `/admin/api/plugin/comment-system/meta` | `data.csrf_token` | `approve`、`delete` |
| Linux 防火墙 | `/admin/api/plugin/firewall/list` | `csrf_token` | `add`、`delete`、`toggle`、`save` |

评论插件首次启动时在私库事务内补齐旧表的内容关联列，替换四个旧列表索引并将 `user_version` 设为 1。已有评论和 Unix 微秒时间保留。默认开启全局审核，客户端的 `auto-publish` 无法取消全局审核。关闭全局审核后，挂载选项 `require-review` 仍可要求审核。旧的 `plugin/content-system` 仅供历史参考，现用内容生成器在宿主内。

防火墙插件在 Windows 上保留平台提示。Linux 上需能执行 `iptables-save`、`iptables-restore` 并能原子写入 `/etc/iptables/rules.v4`。若要避免启动时自动应用规则，可将 `autoApplyOnStart` 设为 `false`。列表的 `liveStatsAvailable` 为 `false` 表示实时统计不可用。发布回归在临时站点使用替身进程和临时规则文件，不操作宿主机防火墙。

## 隔离回归

使用待发布的完整 xs 程序执行隔离回归。主线恢复测试在临时站点缩短会话清理周期，验证安装后和重启后都能连续清理过期记录。

```sh
python -B tools/check_release.py --worktree
python tests/identity_application_e2e.py --exe ./xs.exe --port 19087
python tests/stream_e2e.py --exe ./xs.exe --port 19085
python tests/stream_e2e.py --tls --exe ./xs.exe --port 19086
python tests/channel_e2e.py --exe ./xs.exe --port 19088
python tests/channel_e2e.py --tls --exe ./xs.exe --port 19089
```

TLS 测试使用 Python 的 `cryptography` 包在本机生成临时证书。时间契约测试覆盖 Unix 纪元、负值向下取整、历史日期、真实当前时间和短单调预算。业务测试使用独立数据库，覆盖身份授权、插件重载、计划任务、异步回复、流式超时及 WebSocket 连接的退役。
