# xAdmin 发布评估 · 2026-12-02

**结论：现有回归门禁通过，尚不具备生产发布条件。** 评审基于当时的 xAdmin `bae07e0` 及其未提交工作树、锁定的 Windows x64 xs `f994b63`。动态验证仅使用独立目录和合成站点；没有修改业务源码、配置或数据库。文中的路径与命令是评审记录，不是新版部署指引；现行路径和升级步骤见[数据目录与离线迁移](data-layout.md)。

## 修复与复验

以下审计条目记录修复前的行为。后续已改为会话计数摘要和配置审计脱敏，移除安装种子账号，并增加从提交白名单打包、从解包产物隔离验收。插件配置首写、保存失败回滚、宿主热重载所有权、`perfmon` 线程等待和独立页重启恢复均有定向回归。内容升级增加旧批准镜像的挂载/暂存保全、首次生成前保留已应用修订、历史计划暂停与兼容队列状态修复。死代码及未实现的插件导入导出 UI 已清理，保留兼容 API 的明确失败响应。

Windows 工作树白名单门禁的 34 个脚本分批通过：长跑完成前 27 个后被外部执行时限中止，余下 7 个另批完成；最终变更另跑了安装、SDK、时间、激活、21 包合装及相关内容定向回归。独立临时 Git 仓库也通过正式打包路径核验，未把工作区数据库、配置、转储或预置安装标记带入 ZIP。相关修复已在本仓库分批提交，尚未发布。Linux、压力/长跑和 xs 候选初始化失败回滚仍待验；大包复制、编译、私库备份仍有持锁段，静态刷新本轮仅加批次预算，任务列表只为无筛选路径新增排序索引。若旧宿主此前已经覆盖唯一的已应用包，仍须从备份找回该包；历史待发布值需按该站点时区和来源复核后重新排期。

## 发布阻断（修复前）

| 问题 | 证据与处置 |
| --- | --- |
| **P0：诊断响应暴露活跃后台会话标识** | 静态确认：[会话索引](../modules/session.h#L45) 以标识作键，[诊断快照](../route_http/trace.h#L65) 原样保留键，只遮蔽部分字段。生产默认关闭整表转储，只返回计数和明确允许的元数据。 |
| **P0：全新安装遗留一个种子管理员** | 隔离安装后只计数，得到 **2 条**未删除、带认证材料且角色有效的后台账号。原因是当时的种子 SQL（`bae07e0:install/init.sql`，第 5677 行）插入一条账号，[向导](../modules/install.h#L137) 再插入安装者。未尝试任何旧账号口令。生产种子不应含账号；安装测试应断言只有安装者。 |
| **P0：运行数据与发布文件未隔离** | `db/main.db`、插件库、历史日志、现用配置和 `install.lock` 已跟踪。Git 中的主库副本包含账号、日志、邮件与计划任务（只检查计数）。整树交付还会因 [安装判定](../modules/install.h#L28) 跳过向导。工作树另有四个未跟踪的构建/门禁输入：`include/xadmin/content_time.h`、`modules/plugin_content_activation.h`、`capability-pack/content.static/native/access_refresh.sql`、`tests/content_activation_e2e.py`。用显式白名单从可重建提交组包，排除运行库、日志、私有配置、备份、转储和 `install.lock`，从解包产物验收。 |
| **P1：全新安装首次保存插件配置失败** | 实测：[保存处理器](../route_http/plugin.h#L250) 写入前没有创建 `options/plugin/`。插件可启用，配置保存失败；仅预建目录即成功落盘并生效。用 xrt 创建父目录并检查结果；补干净安装和失败回滚回归。 |
| **P1：已发布独立页面重启后消失** | 实测同一合成页保存后 **200**、重启后 **404**。[初始化](../modules/standalone_page.h#L303) 未加载已发布页；保存和删除后的加载结果也未检查，[删除](../route_http/standalone_page.h#L225) 未核对写结果。启动时加载；刷新应成功后才替换旧索引。 |
| **P1：插件设置可能进入审计日志** | 静态确认：[路由](../route.h#L85) 未遮蔽设置正文，[日志模块](../modules/logs.h#L114) 写入原始正文；隔离安装验证该路由确已启用审计。不要记录配置载荷，改记操作者、动作、目标和结果。未检查历史日志内容。 |
| **P1：SDK 共享头一致性检查失败** | `tests/audit_sdk.py` 报 `modules/value_util.h` 与 `plugin_sdk/value_util.h` 漂移，实际是 `TimeText` 的单位语义和 API 组织差异，不只是换行。用单一权威源、统一单位与名称，并将测试纳入门禁。 |

## 插件宿主与热重载

- **P1：宿主热重载后，在线插件的状态与菜单被旧代清理。实测。** 隔离环境中启用测试插件后，重载宿主，新代 API 仍返回 **200**，但旧代退场后主库的 `status` 从 `running` 变成 `disabled`，`active_generation` 归零，活动菜单从 1 变成 0。[新代登记](../modules/plugin_host.h#L2244) 和[旧代退场](../modules/plugin_host.h#L2437) 使用同一个主库；退场按 `xid` 改状态，[资源清理](../modules/plugin_host.h#L865) 按复用的记录 ID 清理。用跨主机代唯一所有权做条件更新；只有记录仍归退役代时才清除。回归须等旧代退场后检查状态、菜单和权限。
- **P1：`perfmon` 采集线程未退出即可卸载。静态确认。** [plugin/perfmon/main.c:690–721](../plugin/perfmon/main.c#L690) 停止仅改标志，没有唤醒休眠或等待退出，Windows 还丢失了线程句柄；[宿主卸载](../modules/plugin_host.h#L2406) 和[启动失败回滚](../modules/plugin_host.h#L2359) 都可能释放 TCC 映像。改用可唤醒并可 `join` 的线程生命周期，在线程完全退出后再释放状态和代码；修复前不应把此插件作为生产可安全热卸载的组件。
- **P1：开机插件编译失败的诊断写入可能越界。静态确认。** [调用方](../modules/plugin_host.h#L2801) 提供较小的错误缓冲区，[TCC 诊断回调](../modules/plugin_host.h#L1955) 不取实际容量而用固定值。传递实际容量和已写字节数，统一有界追加，并确保回调上下文与编译状态生命周期一致。
- **P1：兼容生成插件的自定义挂载配置可能在下次重载丢失。静态确认。** [保存](../content/templates/managed_main.c.tpl#L1032) 写进当前批准镜像；[下次重载](../modules/plugin_host.h#L2501) 从候选目录装配，随后删除旧镜像。将挂载配置写入稳定的 `plugin_data/<xid>`；迁移时优先保留当前批准镜像里的最新值。`.live/` 不进入源码提交或通用发布包，但已批准镜像与私库属于部署备份和恢复边界。

## 内容升级专项

- **P1：首次切换到批准镜像机制时，已启用站点可能停服。** 旧宿主可以运行修订 N，同时生成但未应用 N+1；[生成发布成功后](../modules/content_generator.h#L2966) 清理上一个包目录。首次新宿主启动若没有 `.live` 镜像，[自启动](../modules/plugin_host.h#L2377) 只允许候选与已应用修订一致（[检查](../modules/plugin_content_activation.h#L193)）。这时没镜像可恢复、又不能启动候选。升级前应保全正在运行的修订；补跨宿主、候选尚未激活时的重启测试。
- **P1：旧兼容包的导入暂存文件可能随批准镜像被清理。** 旧生成源码获取静态资源路径时会落在其自己的 `.live` 镜像；[新的暂存迁移](../content/capability-pack/content.import-export/native/transfer_stage.c#L61) 只扫描候选镜像，[批准后](../modules/plugin_host.h#L2572) 删除上一镜像。补跨宿主的旧源码升级；从候选和旧批准镜像两处定位、校验并迁移暂存文件，确认可读后再删旧镜像。
- **P1：历史待发布内容的计划时间可能漏迁。** [内容时间迁移](../include/xadmin/content_time.h#L69) 只转换基础列，[字段回填](../modules/content_core_generator.h#L263) 原样复制模型字段，[工作流到期查询](../content/capability-pack/content.workflow/native/workflow_store.c#L40) 则按 XRT 毫秒判断。保留 v1 本地日历秒的待发布内容可能被判为已到期；已用合成值验证比较结果，未做生产数据迁移。启用轮询前按来源版本和模型声明转换计划字段，未知格式应暂停并报告。
- **P2：双引擎对队列取消的处理不一致。** [兼容取消](../content/templates/managed_main.c.tpl#L11439) 只改任务状态，[原生队列](../content/runtime/job_queue.h#L20) 却按 `active` 去重并按任务状态轮询。合成 SQL 验证：切回原生后旧记录既不执行又挡住新任务。将取消、重试、去重共用一个事务契约，并清理已有不一致状态。
- **P2：栏目移出受限父栏目后，静态 URL 可能仍显示受限占位页。** [栏目搬移](../content/capability-pack/content.category/native/category_tree.c#L117) 没有触发静态访问状态刷新；[静态读路径](../content/capability-pack/content.static/native/static_artifact.c#L171) 仍使用持久化标志。补换父与批量排序触发子树刷新，以及动态与静态内容一致性的回归。

## 生命周期、资源与性能

- **迁移错误被吞，部分初始化失败不清理。** [modules/database.h:102–110](../modules/database.h#L102) 忽略 SQL 结果却恒返成功，[权限初始化](../modules/auth.h#L5) 可能 `exit(0)`；[内容初始化失败](../main.c#L171) 后，多个模块的清理受尚未置位的 `G_BusinessStarted` 阻挡。另，[身份备份](../src/storage/identity_migration.c#L39) 直接写最终路径，迁移失败后原样重启可能被残留备份阻断。分阶段检查与逆序回收；为备份和迁移记录明确、可重试的状态。
- **内容响应对象泄漏。** [Content_SendData](../route_http/content.h#L4) 创建 `xvalue` 后未释放，[发送助手](../route_http/plugin.h#L2) 不接管对象。统一回复所有权。另，[插件页面加载](../modules/plugin_host.h#L466) 建路径失败可释放未初始化指针，嵌套拼接还丢失中间分配。GCC 核实了未初始化警告；可复用 xrt 的 `xrtPathBuild` 和限长读取。
- **配置热更新状态不同步。** [route_http/plugin.h:266–287](../route_http/plugin.h#L266) 更新实例配置和聚合上下文，却不更新 [旧全局 ABI](../modules/plugin_host.h#L2313)；磁盘回滚结果也未核对。集中处理配置的验证、发布、回滚和所有视图的切换。
- **缩短全局请求锁，而不是直接拆锁。** [请求分发](../modules/protocol.h#L102) 可把模型生成、插件编译等慢操作放在锁内；独立页每次匹配还逐页扫描并重复复制、解析 URI（[查找](../modules/standalone_page.h#L142)）。先测锁等待/持有时间和 p95/p99，再做锁外准备、短事务提交，保留代际和权限一致性。[批准激活](../modules/plugin_content_activation.h#L124) 还在该锁内复制整包、编译并备份整个私库，应优先测大包/大库对无关请求的尾延迟。插件列表也可用一次查询代替逐插件重新 prepare。未实测性能收益。另，[隔离周期回调](../modules/plugin_host.h#L1532) 虽释放请求锁，仍在 [共享调度线程](../modules/sched.h#L1131) 同步执行；给慢静态刷新加预算或有界执行器。任务列表对可选筛选使用 `OR`，`LIMIT` 不限制底层扫描；[列表 SQL](../content/runtime/completed_tasks.h#L35) 在合成库的计划为全表扫描加临时排序，值得拆分查询和补排序索引。

## 可删或可移出交付物

- **无运行用途：** `modules/option.h:757–819` 的 `#if 0` 旧实现；`modules/auth.h:811–953` 未接线的 `Auth_Init` 与两个历史去重函数（若仍需修旧数据，移至显式维护工具）；`modules/standalone_page.h:201–245` 的老入口与清缓存函数；`modules/content_generator.h:529–591` 的未调用分组解析器。合计约 **310 行**。另外可清理 `Form_CStrOr`、`Sched_IsMisfirePolicy`、`Menu_EnsureOptionManagerMenu` 和 `tests/smoke.py:77–78` 空循环。还可删除 `src/net/plugin_channel.c` 只写不读的 `closed` 字段（保留回调锁），以及 `Plugin_ConvertLegacyPaths` 中未使用的查询列 `package_id` 和局部变量 `up`。测试宿主使用的注入接点不能按编译告警批量删。兼容模板中另有 `Managed_BackgroundTaskListLimit`（约 11325 行）无调用；`Managed_SitemapCacheDirty`（约 15256 行）只有源码字符串断言，应先将该断言替换成行为验收再删。
- **假功能而非死代码：** 插件导入/导出 UI 和 API 会走到两个永远失败的处理器（[route_http/plugin.h:293–302](../route_http/plugin.h#L293)）；独立页模板/缓存开关保存配置却不生效（[modules/standalone_page.h:169–198](../modules/standalone_page.h#L169)）。隐藏或明确不支持，避免误导；不要误删内容导入导出能力包。
- **发布包瘦身：** `dev/v1` 约 **46 MiB**，是迁移/资产校验基线，不是生产依赖。根目录转储约 **96 MiB**，不应发包；静态示例和第三方测试文件先核对引用，再从产品包排除。约 **2.9 万行**的 `managed_main.c.tpl` 仍服务兼容引擎，不能直接删；先明确兼容用户、拆出共享实现，再以双向升级回归决定退役。

## 验证与复验要求

- Windows 发布门禁 **27 个脚本全部通过**，包括 21 个原生能力包合装、激活/故障恢复和多项并发读写。xs 哈希、版本与 XRT 来源锁通过。安装向导 **28/28**，时间契约通过；但安装测试原本未断言账号总数。
- 功能 smoke 核对 **757 项** v1 资产后，在干净布局的插件保存处失败；仅在沙箱预建目录后整套功能 smoke 通过。未修原代码。SDK 一致性失败；`git diff --check` 通过（含换行提示）。
- pinned SDK + GCC `-O1 -Wall -Wextra -Wformat=2 -Wshadow` 旁路编译 `main.c` 成功，共 **381 条警告**，含 1 条上游 SDK，并非 381 个独立缺陷。先处理未初始化、截断和误导缩进；未完成 Linux、长跑、高负载或 Sanitizer 验收。
- [现有门禁](../tools/check_release.py#L49) 默认继承环境，[夹具](../tests/smoke.py#L112) 默认备份工作区根主库；本次改用合成环境验证。正式门禁应默认使用合成/脱敏数据，固定环境，禁止优化模式跳过 `assert`，把安装、功能 smoke、SDK、时间、敏感字段与初始化失败回归并入。发布以最终归档验收为准，而非开发目录的测试结果。
