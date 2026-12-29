# xAdmin · 新版 xs 迁移开发线

在新版 xs/xrt 上平移 v1 的后台应用。**当前是第一批可运行迁移，不是完整替代版本，暂不用于替换线上 v1。**

迁移原则：复用业务、数据库和界面；只适配底层接口与应用基础设施。`dev/v1` 保留旧版基线；根目录是新版开发线。

## 启动

**已有站点升级：** 如果 `db/`、`forms/`、`install/`、`options/` 或 `plugin_data/` 仍在应用根目录，先停服，按[数据目录与离线迁移](docs/data-layout.md)用 `tools/migrate_data_layout.py` 预览并显式 `--apply`，再启动新版。启动和热重载都不会自动搬迁数据。

完成迁移后（或在全新部署中），在本目录运行：

```powershell
.\xs.exe .\xs.json
```

默认仅监听 `127.0.0.1:9081`。仓库内的 `xs.exe` 按锁定的 xserver 源码构建，运行 C 脚本和插件时使用内置的 C SDK 与 TCC。版本和校验值见 [运行时锁](tools/xs-runtime.lock.json)。

主库是 `data/db/main.db`，后台管理员协议保持原样；会员身份服务使用新的原始密码协议，详见下文。若 `data/options/global.json` 中配置了 `cp_url`，登录仍走该受保护入口，直接访问 `/admin/login` 返回 404 是原有行为；未设置时才使用 `/admin/login`。

xs 静态层默认 404 与 xAdmin 的标准 HTML 404 共用 [`wwwroot/.errors/404.html`](wwwroot/.errors/404.html)。`xs.json` 和发布配置在 `host_default.static.error_pages` 中指定该文件；请直接编辑这一个 HTML，不要另存第二份。保留 `deny_dotfiles: true`，使文件不能作为普通 URL 访问。为匹配应用侧的 404 缓存策略，xs 静态层也发送 `Cache-Control: no-cache`。这不改变应用对 403、405 或 API 错误的处理。

`tools/migrate_v1.py` 用于从归档 `dev/v1` 导入基线资产，不用于搬迁现有站点。旧导入示例和当时的目标路径见[迁移记录](docs/migration.md)。

## 开发结构

| 位置 | 职责 |
| --- | --- |
| `main.c` | 服务初始化、模块依赖顺序和卸载 |
| `route.h` | 现有 URI 注册清单 |
| `route_http/` | 迁自 v1 的业务处理函数 |
| `modules/` | 值/HTTP 适配、路由、会话、权限、数据库和资源加载 |
| `data/db/` | 主库 `main.db`、插件私库、数据库备份和身份配置等私有文件 |
| `data/forms/` | 站点表单及字段类型定义 |
| `data/install/` | 安装 SQL、默认配置和表单模板，不是当前站点配置 |
| `data/options/` | 站点 JSON 配置；插件配置在 `data/options/plugin/` |
| `data/plugin_data/` | 插件私有数据，不对外直接开放 |
| `install.lock` | 应用根目录的安装标记，不移入 `data/` |
| `page/`、`template/` | 受控页面、服务端模板，不对外直接开放 |
| `wwwroot/` | 网站公开资源：图片、前端 JS/CSS 等 |
| `includes/`、`librarys/` | 额外的第三方 C 头文件、链接库 |
| `data/uploads/`、`data/sched/` | 受控附件及计划任务文件；本次迁移不改变这两个目录 |
| `plugin/` | 插件包，与插件私有数据分开 |

内置能力包位于 `content/capability-pack/`。升级时，新目录中的包优先；旧根目录 `capability-pack/` 中没有同名 `packId` 的本地包仍可加载。基础内容模型的原生 C 插件、私有 SQLite、页面模板和兼容迁移见[内容系统原生核心](docs/content-native-core.md)。

## Windows x64 发布与隔离门禁

```powershell
# 开发中：只验收白名单内的工作树文件（含明确列出的未跟踪源码），不生成发布包
python -B tools/check_release.py --worktree
# 发布前：从同一个已提交的候选版本验收并打包（默认均为 HEAD）
python -B tools/check_release.py --revision HEAD
python -B tools/package_release.py --revision HEAD
```

需要 Windows x64、Python 3.8+ 和 Git。两条命令都校验 `xs.exe` 的 SHA-256、版本/扩展输出和锁定提交中的 XRT 来源清单；默认从相邻的 `xserver` 仓库读取 Git 对象，也可用 `--xserver-source <路径>` 指定。打包只读选定提交中的 Git 文件，不采纳暂存区、工作树或 Git 中的运行数据。`tools/release-files.txt` 精确列出发布输入；新增发布文件要更新白名单。安装种子必须无账号、计划任务和其他运行记录。

ZIP 默认写入 `dist/xadmin-<提交短哈希>-windows-x64.zip`，也可用 `--output <新路径>`。包内 `data/options/`、`data/forms/` 和 `xs.json` 来自安装或发布默认文件，而不是复制当前站点的配置；不含数据库、凭据、日志、运行数据、旧版树或 `install.lock`。解压到一个**新目录**，在该目录运行 `.\xs.exe .\xs.json`（PowerShell 中使用 `./xs.exe ./xs.json` 亦可），从 `http://127.0.0.1:9081/` 完成安装。不要覆盖已有站点。

门禁在临时目录中组包、解包，再用干净环境和安装种子运行时间契约、SDK、功能 smoke、安装、主线恢复及内容/插件回归，默认清理临时目录。用 `--verify-only` 仅校验快照、种子和运行时；`--test <脚本名>` 可重复指定子集；`--keep-workspace` 保留现场，`--temp-root <现有短路径>` 可减轻 Windows 路径长度问题。

旧版资产哈希独立校验：在含 `dev/v1` 的源码仓库运行 `python -B tests/smoke.py --assets-only`。发布门禁显式使用 `--skip-assets`，不把 `dev/v1` 带入快照。直接运行功能 smoke 时默认使用安装种子；只有迁移回归需要时才用 `--source-db <合成迁移样本>`，源文件只读，不要使用真实部署库。

## 已跑通的第一条链路

HTTP 请求 → 静态/动态路由 → 方法槽 → 会话与权限 → 原业务 SQL → 原页面/模板或 JSON 响应。

已接入 61 个旧 URI，涉及登录、后台权限、会员及会员权限、菜单、日志、品牌信息和会员基础 API。管理员增删改查、会员注册/登录/资料/余额查询/注销已有隔离回归；其他已接入功能的测试覆盖见迁移记录。

旧路由使用 `XHTTP_METHOD_ANY`，保留回调内原来的方法分支和响应契约。新路由可单独注册 GET、POST 或 CRUD；同一 URI/方法重复注册会警告并覆盖该槽，空槽返回 405 和 Allow。动态参数由 `xsReqRouteValue()` 返回借用视图。

## 后台登录期限

在「设置 → 全局配置 → 后台登录」调整登录期限，普通登录和两步验证登录共用这些设置：

| 配置 | 默认值 | 范围 | 生效方式 |
| --- | --- | --- | --- |
| 后台登录保持时间 `admin_session_timeout_minutes` | 120 分钟 | 1–43200 分钟 | 未勾选记住登录时的空闲期限，有效操作续期；保存后按现有普通会话最后活跃时间立即调整 |
| 记住登录保留时间 `admin_remember_days` | 7 天 | 1–30 天 | 勾选后 Cookie 与服务端会话均从登录时起保留指定天数，操作不延长到期日，应用于后续登录；两步验证完成和凭据轮换保留该模式 |
| 同账号最多登录数量 `admin_session_limit` | 5 | 1–100 | 后台会话超限时退出最久未活跃的会话，降低上限立即执行 |

`data/options/global.json` 中缺失的旧版字段会在读取时补齐，保存时再写回；缺失或无效的配置值使用默认期限。后台会话仍保存在内存中，重启或重载服务后需重新登录。

「后台登录保护」提供失败锁定次数（默认 5 次，范围 1–100）和初始冷却时间（默认 300 秒，范围 1–86400）。按后台来源 IP 独立计数，登录成功清零；连续触发时冷却时间按触发次数递增，新锁定使用当前配置。

「短信与邮箱验证码」提供有效期（默认 300 秒，范围 30–3600）、同一目标发送间隔（默认 60 秒，范围 1–3600）和每 IP 每小时申请次数（默认 20，范围 1–10000）。验证码创建时间、接口返回和送达内容使用同一期限；已有验证码和目标频率窗口保留原到期时间。验证器 MFA、敏感操作二次确认的期限独立于这组送达配置。

## 后台日志自动清理

「设置 → 全局配置 → 后台日志」配置保留天数（默认 7 天，范围 1–3650）、自动清理开关（默认关闭）和每日清理小时（默认 3，范围 0–23，服务器本地时区）。手动「清理过期日志」和自动任务使用相同保留天数，删除 `createTime` 早于当前时间减去保留天数的后台操作日志。

配置加载或保存后按固定标识 `xadmin.admin.logs.cleanup` 同步唯一的内建计划任务，无需手动创建；重复保存、重载不会重复建任务，也不按名称覆盖用户任务。启停和时间设置由全局配置管理，任务列表提供配置入口、立即执行和运行日志；禁止直接编辑、复制、删除或单独启停系统任务，任务导出不包含它。

执行器直接使用独立 SQLite 连接清理，复用计划任务的运行日志、禁止重叠执行和失败重试（最多 2 次，间隔 60 秒）。停机错过执行后补跑一次，并恢复意外中断留下的运行标记；关闭自动清理后暂停任务，手动清理仍可使用。启动顺序为计划任务结构初始化 → 日志与全局配置初始化并同步任务 → 启动调度线程，卸载时先等任务结束再释放日志模块。同步失败会报告配置已保存但任务未同步，修复数据库后重新保存可恢复。

## 会员身份服务

账号、已验证手机、已验证邮箱均可登录，支持 GitHub / 微信授权、JWT、持久会话、验证码换绑和找回、验证状态展示及安全问题辅助恢复。用户页面 `/account/index.html`；后台前台用户工具栏提供账户与登录设置。配置私有保存于 `data/db/identity.json`，第三方与送达服务默认未启用。

部署、API、客户端更新和功能验证见[身份服务文档](docs/identity-api.md)，数据库结构变更见[身份数据库迁移](docs/identity-migrations.md)，实施记录见[实施方案](docs/账号与身份服务实施方案.md)。尚未验证真实第三方应用及短信/邮件，需网站配置自己的凭据。

短信支持注册式平台适配，内置阿里云、腾讯云、华为云、百度、云片、创蓝、容联、SUBMAIL 与通用 Webhook；验证码校验复用身份服务，通知使用后台模板。扩展和接入见 [短信服务接口](docs/sms-service.md)，真实运营商送达仍需配置凭据后验证。

## 联网搜索插件

`plugin/web-search` 提供博查和 z.ai 的统一会员搜索 API `/api/v1/search`，复用 JWT/Cookie、已验证联系方式和 CSRF；密钥仅存服务端，额度持久化，慢请求使用异步路由。后台插件管理启用后，菜单「联网搜索」管理密钥，插件配置管理平台和额度。部署、接口、平台差异与验证边界见 [联网搜索服务文档](docs/web-search-service.md)。真实平台在线检索仍需配置自己的密钥验证。

## 验证

需要 Python 3，只有标准库依赖：

```powershell
python tests/smoke.py --functional-only
python tests/smoke.py --functional-only --protected-entry
python tests/admin_session_settings.py
python tests/admin_session_settings.py --protected-entry
python tests/global_config_e2e.py
python tests/global_config_e2e.py --protected-entry
python tests/mainline_recovery_e2e.py
```

测试默认监听 `127.0.0.1:19081`，使用 `tests/.runtime/` 下的独立数据库副本和临时账号，不写入站点的 `data/db/main.db`。也会校验 757 项 v1 页面、模板、静态资源及插件资产的 SHA-256。测试专用 URI 只存在于 `tests/host.c`，正式入口不包含它们。

`tests/write_regression.py` 随 smoke 测试自动执行，覆盖管理端写入失败、零影响行、失败后重试、删除账号撤销所有会话，以及权限关联迁移和余额流水的事务回滚；故障注入仅作用于测试库。

`tests/admin_session_settings.py` 默认使用端口 19181，覆盖旧配置兼容、两个保存入口的类型与范围校验、期限立即生效、续期、过期及撤销后不复活、启动恢复和无效配置回退；`tests/mfa_e2e.py` 同时验证两步验证登录使用当前 Cookie 保留期限。

`tests/global_config_e2e.py` 默认使用端口 19189，覆盖登录数量与锁定、验证码的存储/送达/接口期限和限流，以及系统任务唯一性、自动执行、故障重试、重启补跑、禁用、手动清理联动和同步失败报告；全部使用隔离数据库和测试送达适配器。

`--port` 可换端口。测试结束后会停止自己启动的 xs，退出时删除本次临时站点，失败时先输出日志末尾。可用 `XADMIN_TEST_RUNTIME_ROOT` 指定临时目录的父目录。显式指定 `--keep-running` 时，测试成功后会保留正在运行的预览实例，并输出 PID 和路径。预览结束后请停止该进程并立即清理对应目录。预览账号 `migration_smoke` / `Temporary-test-only-9081` 仅属于测试库，不要把测试入口或测试目录用于部署。

详细的范围、兼容约定和后续接入顺序见 [迁移记录](docs/migration.md)。

## 账号与身份服务开发

本批范围和实施顺序见 [账号与身份服务实施方案](docs/账号与身份服务实施方案.md)。统一账号、已验证手机、已验证邮箱的登录，补充 JWT、持久会话及 GitHub、微信登录；全部会员接口使用 `/api/v1`，不加入搜索或模型业务。当前先完成 xs 依赖升级，应用身份流程按文档分批实施。

升级 xs 前可用候选产物运行隔离回归：`python tests/smoke.py --functional-only --exe ../xserver/release/xs.exe`；受保护后台入口另加 `--protected-entry`。`--functional-only` 跳过并行请求与大数据计时检查，保留功能、写入失败和生命周期回归。夹具关闭继承的邮件发送、计划任务和插件自动运行，避免执行用户数据库里的外部任务。

前后台已支持验证器两步验证、一次性恢复码和本地应急恢复。绑定后所有登录入口执行 2FA，使用方法、客户端接入和密钥备份要求见 [两步验证说明](docs/two-factor-auth.md)。
