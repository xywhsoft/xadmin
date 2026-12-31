# 内容系统原生核心

内容模型生成原生 C 插件，每个生成插件使用自己的 SQLite 数据库。插件清单中的 `runtime.contentEngine` 记录生成路径。全部 21 个内置能力包都支持 `native-core`。需要旧装配方式的自定义包与部分历史字段规则仍可使用 `managed-compat`。预检按字段提示兼容原因。两条路径沿用同一插件 ID、后台入口和私有数据库。

## 模型修订和发布

模型管理页通过 `GET /admin/content/types?overview=1` 分页读取模型概览。每项的 `pagesJson` 只包含页面配置，缺少配置时为 `{}`，模型定义损坏时为空字符串。省略 `overview` 时仍返回完整的 `specJson`。编辑单个模型时可直接读取 `GET /admin/content/type?xid=site.blog`。

编辑器预检和保存使用同一份表单快照。预检会读取已有插件私库，包括已恢复到磁盘但尚未启用的私库，将列标记为新增、保留或类型冲突。遇到类型冲突时，先确定新的存储键或单独迁移数据。预检不会写入业务表。

删除模型也必须传入当前 expectedRevision。保存、生成候选插件、启用或重载是三个独立操作。如果另一个窗口抢先保存，请重新加载模型再对照修改。保存接口仍兼容裸模型 JSON，新客户端应向 `/admin/content/save` 提交 `{"spec":{...},"expectedRevision":3}`，新建时修订号填 0。生成请求使用保存返回的修订号，例如 `{"xid":"site.blog","expectedRevision":4}`。

“修订与迁移”支持比较历史版本和当前表单、恢复旧配置、复制到新模型、导入导出 JSON，以及从回收站恢复模型。恢复历史配置会追加修订，恢复已删除模型会沿用原模型 ID 和修订并恢复能力包关联。二者均须另行生成和启用才能更改运行中的插件。模型历史不包含文章、订单、附件或私库快照。

### 编辑器草稿和迁移

编辑器在当前标签页的 sessionStorage 中暂存输入，刷新后可手动恢复。关闭标签页会结束该草稿会话。服务器已有更新时显示差异，不自动覆盖。草稿包含模型配置，使用共享设备时请清除草稿。左侧字段支持拖放排序，“页面”提供表单、列表、详情与手机宽度示意。实际页面以生成后的模板和权限为准。

在“生成”中选择存储列，输入新的存储键并预检，再应用到表单。列向导支持沿用旧键与新增列，保留原列。若需转换现有值，请先在备份上单独验证数据转换规则。向导不会删除列或静默改写存量值。

## 主题、栏目和能力包商店

在“页面”页签选择保留模板样式、墨印或青林。原生生成器会把主题样式写入列表和详情模板。自定义模板要保留小写的 `</head>`、`<body>` 和 `</body>`。标准后台、公开列表、详情页可单独启用或关闭，独立能力包路由和 JSON 接口有各自的权限及可见性规则。

```json
{
  "pages": {
    "public": true,
    "detail": true,
    "theme": "ink",
    "siteModels": ["site.blog", "site.downloads"]
  }
}
```

先保存目标模型，在上线前启用相应插件。关联栏目按 `siteModels` 排序，最多八个，目标必须开启公开页面。列表和详情都提供栏目导航。原生模型通过进程内服务渲染各栏目的最新可见标题，沿用当前会员的权限，不传递其他栏目的阅读口令。旧插件或未提供服务的栏目由浏览器补载。默认每栏五条，可用 `pages.siteLimit` 设置 1 至 12 条，`pages.siteLayout` 支持网格 `grid` 和纵向排列 `rows`。在编辑器的页面设置中拖动栏目排序。从模型列表的站点管理入口查看各首页的修订与依赖，多个首页按插件路径区分，共享宿主和会员体系。栏目标题、实际插件标识和详情页开关在生成时确定，变更这些配置后请重新生成关联首页。主题和栏目组合依赖原生引擎。

在“能力包商店”选择模型，预检安装、更新或移除，再确认保存模型修订。安装会递归选择并锁定所需的能力包，预检中列出变动的版本。可对旧模型执行“预检锁定全部版本”。已启用的包只要声明了 `packVersion`，预检、保存、恢复和生成就要求与本机登记版本一致。旧模型可继续使用未锁定的本机包。移除会从当前模型移除实例配置，历史修订仍然保留，已有业务表和共享代码不会被清除。

### 创建与发布能力包

在单独的工作目录开发第三方原生 v1 包。以下示例使用 Python 3.10 或更新版本。在仓库根目录运行时，`work` 与 `dist` 应为开发者自己的空目录。

```powershell
python tools/content_pack.py new acme.note --root work
python tools/content_pack.py check work/acme.note
python tools/content_pack.py build work/acme.note --out dist
python tools/content_pack.py catalog dist
```

模板在模型中添加一个文本字段。扩展时把源文件、头文件、公开资源、模板和迁移明确列入 `pack.json`，表单文件用 `config.globalForm` 和 `config.instanceForm` 声明。只打包清单声明的文件。依赖写入 `requires.packs`，被依赖包的 `native.order` 应排在使用者之前。工具检查包标识、版本、清单引用、归档内容和目录内的依赖环，实际的编译与运行仍需用隔离模型验收。每份目录对同一标识提供一个版本，升级时生成新目录并保留旧目录。

将 `dist` 内的目录文件和 ZIP 一起托管在同一 HTTPS 路径下。通过可信渠道单独传递命令打印的目录 SHA-256。站点运维先审查代码，再运行同步。下面的域名、摘要和站点路径需要换成实际值。离线验收时可将 URL 替换为本地 `dist/catalog.json`。

```powershell
python tools/content_pack.py sync https://packages.example.org/stable/catalog.json --sha256 "目录摘要" --site "站点根目录"
```

同步只接受直连 HTTPS 或本地目录文件。先核对目录摘要和每个 ZIP 的摘要，检查声明和文件名后再将版本放入 `data/content-store/cache/<sha256>`。单包最多 8 MiB，单次同步最多 64 MiB。全部通过后原子更新 `data/content-store/catalog.json`。失败时保留旧目录。只允许可信运维写缓存，备份时包含整个 `data/content-store`。摘要用于核对已审查的归档，不能证明发布者身份或代码质量。

管理员从“在线目录”按依赖顺序登记，不能覆盖内置包或原有本地包。登记只更新全站可选版本。商店包在模型中同时锁定 `packVersion` 和 `packSha256`，生成时与登记记录比较，不会逐文件重新计算摘要。切换版本后，受影响的模型需要重新预检、确认修订并生成，最后在插件管理中启用或重载。原来运行的插件继续使用已批准的镜像。回退时重新同步并登记旧目录版本，再恢复匹配的模型修订。涉及存储变更时需先确认迁移兼容性并保留私库备份。

## 生成与运行边界

| 位置 | 职责 |
| --- | --- |
| `modules/content_core_generator.h` | 解析模型，生成列和迁移计划、字段绑定、查询投影、模板和后台资源快照 |
| `modules/content_native_packs.h` | 源文件和资源部署、包依赖和排序、配置快照、生命周期与写入接线 |
| `content/templates/core_*.c.tpl`、`core_*.inc.tpl` | 连接插件生命周期、静态路由表以及详情、列表和写入流程 |
| `content/runtime/` | SQLite 迁移与语句复用、类型读写、xrt 页面渲染 |
| `content/capability-pack/` | 以 `pack.json` 为入口的内置及本地内容能力包 |
| `generated/model.inc` | 当前模型的列、绑定、投影、排序和过滤 SQL |
| `generated/assets.inc` | 当前版本的页面、表单元数据和接口契约 |
| `runtime/migration.plan.json` | 该版本的自定义列、类型及启动时执行的条件迁移 SQL |

启动时按 `packId` 登记能力包并刷新源目录。优先使用 `content/capability-pack/`；旧根目录 `capability-pack/` 只为新目录中没有同一 `packId` 的本地包保留读取兼容。目录迁移不改变包 ID、全局选项、模型挂载或生成插件内的文件布局。

生成将候选包发布到 `plugin/<xid>/`。启用或重载时，宿主将候选包复制到 `.live/<xid>/` 的版本目录，从同一版本编译并读取页面、模板与静态资源。正常重启直接加载上次批准的版本。修改候选目录中的资源后，通过重载发布。

通过后台启用或重载时，宿主在独立的候选目录编译源码。编译使用现有异步线程名额，网络线程可继续接收连接。名额已满时返回失败，可稍后重试。后台在操作结束后收到最终结果，随后该 HTTP 连接关闭。编译期间旧版继续服务。同一插件的启停、重载、配置保存、重新生成，以及后台的宿主、服务器和 XS 重载操作会提示稍后重试。切换前若旧版仍有未结束的并行请求或服务租约，本次切换会取消，旧版保持运行。

切换版本前，宿主用 SQLite Backup API 保护当前私库。候选包启动成功后，宿主在主库同一事务内记录活动版本、已应用的模型修订和镜像审批结果。任一登记被跳过都会取消激活。重启或回退到已批准的镜像时无需重写模型修订。卸载旧镜像前，宿主保全旧代码写在镜像里的挂载配置和暂存文件。暂存内容冲突或缺失时拒绝激活，先从保留副本恢复文件，再重试。待发布草稿的历史时间不按数值猜测单位；不符合当前 XRT UTC 毫秒契约的记录会被阻止并计入 `blockedTimestampCount`，应人工核对后重新排期。若切换被拒绝或进程中断，先关闭候选实例，再恢复私库并使用先前获准的版本。包复制和私库备份发生在版本切换阶段。升级前备份主库、插件私库、`plugin/`、`data/plugin_data/` 和 `.live/`，不要用新安装包覆盖站点。站点仍使用旧根目录数据路径时，须先按[数据目录与离线迁移](data-layout.md)停服搬迁，不能依赖插件启用或重载代为搬迁。首次使用批准镜像机制时，生成器会先保全仍在候选目录中的已应用修订；若该修订在旧版本里已被覆盖且没有备份，必须先恢复匹配修订的包，不能把未批准候选当作旧版本启动。重新生成并重载可应用新版模板与能力包。

启用或重载插件时检查并迁移私库，编译 xrt 页面模板。主连接为每个列表范围准备计数和默认排序查询，检查返回列数。其他排序和游标查询在各连接首次使用时准备并缓存。基础详情按 ID 执行一条参数化查询，独立读连接在组装完数据后即归还，随后再序列化响应。列表在 SQLite 内完成过滤、排序和分页。精确计数与取数共享同一读快照。写入直接绑定声明的 SQLite 列。

无需访问策略或包投影状态的公开列表注册为独立读路由。详情同时要求无附加字段回调与自定义详情键。它们复用该插件的只读连接池，默认四个连接，可用 pages.readerPoolSize 配置 1 至 16 个连接，每个连接首次使用某个固定查询时准备语句。纯核心模型的写请求按私库锁串行。宿主持有执行引用到处理函数返回。注册了任意 C 扩展投影或访问策略的路径继续沿用宿主串行契约。静态文件在锁内完成鉴权和打开，打开后的文件由宿主在锁外读取和发送。

纯 SQL 投影可以在 `native` 声明 `parallelProjection: true`。评论、点赞、浏览统计、标签、专题已选用该模式。投影与关联查询必须能在独立只读连接上运行。带有记录回调的投影、阅读策略、未声明并发能力的投影继续在宿主上执行。挂载能力包后的写操作、插件编译和切换时的数据库备份仍有串行开销。

管理员 GET `/admin/api/plugin/<插件标识>/reader-stats` 可查看池大小、借用次数、当前和峰值使用量、等待次数及累计等待毫秒数。未启用并行读取时池大小为 0。

付费阅读在列表、栏目、公共查询中按请求延迟载入该会员在本内容库的已结算资产。计数与取数共用权益集合，查询完成后释放。下一次请求立即反映退款。旧计费服务或超大权益集合回退到逐条核实。详情仍执行单次查询。用 `python -B -X utf8 tests/content_paid_bench.py` 对比五万行下普通分页和游标分页。

每个原生私库连接启用 SQLite 查询计划稳定性保障。常规绑定复用同一查询计划，热点查询所用的索引可以随能力包版本显式声明。

## 字段与迁移

- 公共基础列包括内容 ID、标题、状态、草稿标记、分类 ID，以及创建、更新、首次发布和软删除时间。栏目提供者负责分类管理。原生核心保留 `category_id` 并返回 `categoryId`。
- 自定义字段优先使用 `storage.type`，其次使用字段类型。文本、整数、布尔、实数分别生成有类型的读写。`storage.key` 决定物理列 `f_<key>`，缺省使用字段名。编辑器重命名字段时会保留原列键。已有列的 SQLite 类型不匹配时，新的原生实例启动失败，已有数据保留。
- `images`、`files`、`checklist` 和 `storage.type: "json"` 使用各自的物理列。前三种接受数组，保留顺序。结构化值以 JSON 文本保存，读取时只解析查询投影中该字段的值，兼容版本切换保留数组、对象和标量类型。
- `validation` 支持 `min`、`max`、`minLength`、`maxLength`、`minItems`、`maxItems`、`pattern`。长度按 UTF-8 字符计，正则要求匹配完整文本并在插件启动时准备。格式错误的校验、与字段类型冲突的数组约束和倒置的范围在预检、保存和生成时拒绝。旧版扩展规则仍可进入兼容路径。写入和导入预检复用校验。可排序字段设 `sortIndex: true` 即为该物理列声明排序索引。
- `public: false` 将字段排除在公共数据、搜索、筛选和排序之外。模型的标题和状态是公共基础字段。包含私有字段的模型须使用原生核心。
- `pages.detailFields` 和 `pages.publicListFields` 分别指定公开详情和列表的数据投影，缺省为全部公开自定义字段。字段配置 `sortable` 和 `filterable` 后，可用 `sortBy=<字段名>` 和 `f_<字段名>=<值>`。`searchable: false` 排除通用搜索。
- 原生写入以类型列为准。旧库的 `payload_json` 保留用于兼容，模型切换引擎时，启动迁移同步必要的字段值。两种引擎都直接将 XRT 的公元 UTC 毫秒写入 `content_item` 的基础时间列，并在首次发布时写入 `publish_time`。旧数据缺少首次发布时间时，以符合发布状态的记录的创建时间补齐。
- 重新生成并重载站点会在私库启动事务内把旧 Unix 微秒和 v1 本地日历秒迁移为 XRT 时间。v1 本地日历秒按部署时区还原。详情和列表的数值型基础时间字段随之使用 XRT 毫秒，已有的日期文本按同一时刻格式化。按更新时间分页的客户端从 `cursor=start` 获取新游标。私库升级后，宿主拒绝启动没有新时间格式声明的旧包。

## 页面和表单

`/plugin/<xid>` 用 xrt 渲染公开列表，`/plugin/<xid>/detail?id=<id>` 渲染公开详情。既有 `/api/plugin/<xid>/list` 和 `/api/plugin/<xid>/detail` 继续提供 JSON。详情的 `content` 包含基础字段和 `content.data` 中的模型字段。列表有 `data`、`title`、`query`、`page`、`pageSize`、`count`、`previousPage` 和 `nextPage`。xrt 默认对动态 HTML 输出做转义。

公开列表可用 `cursor=start&limit=20` 读取最新一页，下一次把 `nextCursor` 原样传回。可指定 `sortBy=update_time` 或 `sortBy=id`，并保持排序方向和过滤条件一致。游标模式返回 `hasMore`，需要精确总数时再传 `count=1`。

工作台可载入博客和下载站。方案定义位于 `content/presets/catalog.json`。博客使用平坦栏目、评论、永久链接和后台静态化。下载站使用多级栏目、媒体、搜索和有序附件，文件下载仍走宿主附件接口。

在已生成的包内使用 `custom/index.html` 或 `custom/detail.html` 提供页面。调整后重新生成并重载插件。原生插件使用生成时的页面快照。空的详情模板也会按 ID 查询和检查可见性。页面里的 `{{#form}}` 原始块沿用 xAdmin 表单定义和控件渲染，并在站点生成时展开。后台内容编辑继续使用模型生成的表单 schema。

## 原生能力包入口

能力包在 `pack.json` 中声明 `native.version: 1`。下面的声明展示一个包如何提供 `comment.h`、独立的 C 实现和资源。

```json
{
  "native": {
    "version": 1,
    "order": 120,
    "headers": ["code/comment.h"],
    "sources": ["code/comment.c"],
    "files": ["view/thread.html"],
    "publicFiles": ["assets/thread.css"],
    "migrations": [{"version": 1, "file": "schema.sql"}],
    "start": "Comment_Start",
    "stop": "Comment_Stop",
    "routes": [{"scope": "public", "path": "/comment/list", "handler": "Comment_List"}]
  }
}
```

- `headers`、`sources`、`files` 和迁移输入原样部署到 `generated/packs/<packId>/` 下。头文件由生成入口直接 `#include`，C 源文件加入 TCC 的编译清单。`comment.c` 与 `comment.h` 同目录时，可正常写 `#include "comment.h"`。`pageFiles` 部署到 `page/content-packs/<packId>/`，`publicFiles` 部署到 `static/content-packs/<packId>/`。重新生成时，上一版清单记录的包文件随部署更新或移除。
- 多个 C 文件默认各自编译。包可设置 `native.unityBuild` 为 `true`，让同一包的源文件按声明顺序共用一个翻译单元，减少重复编译公共头文件的开销。包内的静态名称不能冲突，头文件需防止重复包含，局部宏使用后及时取消定义。不同包独立编译。生成器保留完整的 `build.sources`，在 `build.sourceGroups` 中按路径标记包 ID。已有插件重新生成并重载后生效。
- `embed` 的每项指定 `file` 和 `symbol`。纯文本文件与代码一起部署，编译版本还会提供对应的 `const char[]`。包可在初始化时编译 HTML 模板，旧运行实例仍能使用自己的模板版本。
- 后台组件模板可在 `embed` 声明 `domSuffix`，由生成器填充 `PLUGIN_XID` 和 `PLUGIN_DOM_ID_BASE`。页面中的前端模板语法保留原样。
- `index` 可声明 `head` 和 `body` 片段，以及 `bool (xvalue* page)` 数据函数。首页通过 `{{PACK_INDEX_HEAD}}` 和 `{{PACK_INDEX_BODY}}` 选择接入位置。自定义首页省去这两个位置时，生成代码省去这些数据调用。
- `detail` 可声明 `head`、`body` 和 `bool (xvalue* page, XS_RequestObject, xvalue* session)` 数据函数。公开详情通过 `{{PACK_DETAIL_HEAD}}` 和 `{{PACK_DETAIL_BODY}}` 选择接入位置。数据函数在可见性校验通过之后、xrt 渲染之前执行，`page.content` 提供本次查询的内容。详情 API 保持独立的 JSON 查询路径。
- `detailFields` 声明 `bool (xvalue* item, XS_RequestObject, xvalue* session, bool admin)`。核心在可见性校验通过后调用它，填充详情 JSON 和详情页共用的内容对象。返回失败时终止读取。后台详情通过 `admin` 标识。
- `detailMissing` 声明 `bool (const char* key, XS_RequestObject, XS_ResponseObject, xvalue* session)`。使用详情键的公开 HTML 查询未找到内容时，生成代码直接调用该函数。函数已经发送响应时返回 `true`，否则继续返回标准 404。
- `readFields` 的 `record` 类型声明一组连续的 SQL 列。用 `columns` 指定列数，`expression` 指向 C 字面量宏，`read` 指向 `bool (xvalue* item, sqlite3_stmt* row, int offset)`。声明 `scoped: true` 时，读取函数增加最后一个参数 `bool admin`。可用 `join` 引用包里的 SQL 连接宏。生成器把这些声明编入详情和列表投影，启动时核对准备好的列数，计数查询独立准备。连接应保证每条内容最多匹配一行。
- `fields` 的 `allowExisting` 可让包沿用用户已经声明的同名字段。用户的列名映射、校验和公开范围随模型保留。
- `detailKey` 声明 `field`、`role` 和 `parameter`，可附上 `legacyColumn`。核心用模型已有的公开文本字段生成详情索引和查询。升级时，普通字段和旧 JSON 中均没有值的记录可以从旧列导入。同一参数可用于后台详情、公开详情和站点详情，公开查询在 SQL 中应用阅读策略。
- `readFields` 用 `name`、`type` 和 `expression` 声明包的只读字段。类型支持 `integer`、`boolean`、`text` 和 `real`，表达式是包头文件中定义的 SQL 字面量宏。`object` 类型用 `keys` 指定一组输出，通过一条 SQL 表达式读取有界的关联数据，再将声明的键填入 `xvalue`。生成器检查名称冲突，并将表达式编入详情与列表。
- `integerConstants` 用 `option` 和 `symbol` 将已校验的整数选项写成 C 字符串常量，适合包查询中的固定行数上限。`listFilters` 用 `parameter` 和 `predicate` 声明列表条件。谓词宏接收生成器分配的整数参数占位符，公开查询、后台查询和总数查询使用相同的包筛选条件。
- 包按 `native.order` 升序装配，相同值按 ID 排序。缺省使用 `pack.json` 的 `sort`。`requires.packs` 中的依赖必须一起启用且先装配。仅支持原生装配的包需要原生模型和依赖。已验证拥有兼容实现的包可以声明 `legacyCompatible: true`。
- `fields` 使用和内容模型一样的字段声明，支持只有字段的能力包。`configure` 接收一次生成版本的 xform 配置快照，优先级依次为表单默认值、全局选项和模型实例值，后者覆盖前者。配置对象仅在调用期间借用。公开元数据省略包配置与挂载值。
- `start` 采用 `bool (sqlite3*, XAdminPluginHandle, const char* xid)`，适合准备该包的语句和注册资源。声明 `stop` 时签名为 `void (void)`，它也负责清理由失败的初始化留下的资源。路由的 `scope` 支持 `public`、`admin` 和 `view`，请求方法由普通 C 处理函数检查。
- `native-core` 启动期间，宿主把主库的路由、菜单、权限和默认角色授权与版本审批一起提交，提交后再刷新权限缓存。`start` 使用传入的私库连接，主库登记通过 SDK 完成。私库启动事务由生成的内容插件管理，主库事务由宿主管理，回调内请勿自行开启、提交或回滚。启动时替换动态路由组使用 `XAdmin_CommitDynamicRouteGroup`。
- `ready` 采用 `void (void)`，在私库启动事务提交且宿主批准激活后按装配顺序调用。依赖已批准版本的文件迁移可放在这里，未完成的迁移可在下次启动重试。
- `adminPermission` 将包的 `admin` 和 `view` 路由绑定到 `contracts.permissions` 中声明的命名权限，例如 `comment.view`。启动时按 `<插件 ID>.<权限名>` 注册并复用已有授权。
- 每条 `admin` 或 `view` 路由可用 `permission` 选择同一契约中声明的命名权限。未指定专属权限的路由沿用宿主的后台权限映射。
- SQL 迁移版本须递增。启动事务内检查已应用版本的内容摘要并执行新版本。迁移失败或包启动失败时回滚该次启动的私库修改。已应用的 SQL 文件保留，升级增加新文件。
- `beforeWrite` 和 `afterWrite` 采用 `const char* (sqlite3*, const ContentMutation*)`。返回 `NULL` 允许写入继续，返回错误文本时回滚正文与包的写入。`afterCommit` 采用 `void (sqlite3*, const ContentMutation*)`，只在写入成功提交后执行。`ContentMutation.time` 使用 XRT 毫秒。包自己的导入或编辑路由可调用 `content_pack.h` 中的 `Content_ApplyMutation`，使用同一套写入流程。未声明事务内回调的模型继续使用 SQLite 的单条语句事务。
- `prepareWrite` 声明 `const char* (sqlite3*, ContentMutation*)`，在事务开始前检查和调整本次写入。处理函数可在确实需要调整字段时调用 `Content_EditMutationData`，由核心复制并释放本次写入的数据。返回错误时，核心停止写入。
- 批量写入通过 `Content_BeginMutationBatch`、`Content_ApplyBatchMutation` 和 `Content_EndMutationBatch` 复用单条写入的模型绑定与回调。每行有保存点，调用方可以在外层事务追加批次记录。`prepareWrite` 在单行保存点之前执行，批量场景下可以把被拒绝的操作记录到外层事务。`afterCommit` 在整批提交后收到该行当时的快照。
- `catalog` 指向后台列表的 C 路由处理函数。生成器使用包 ID 接到旧的 `/pack/list?pack=...` 入口，查询与筛选由包负责。
- `writeSnapshots: true` 让写入回调借用类型化的写前、写后记录和字段信息，并获取本次是否进入公开状态。只依赖写后记录的包可以声明 `writeSnapshots: "after"`。核心读取模型列并复用字段映射，省去展示型投影和时间格式化。快照只出现在启用该选项的模型里，回调结束后释放。
- `completedTasks` 启用完成任务记录和后台查询。同步操作可通过 `Content_RecordCompletedTask` 把结果记录到当前私库事务，后台任务页使用 `/task/list?summary=1`，只取任务 ID、类型、对象类型与 ID、状态、进度和完成时间。省略 `summary` 时列表仍返回完整记录，`/task/detail` 始终返回完整记录。
- `backgroundTasks` 同时启用后台任务的创建、取消和重试接口。创建和重试写入待处理状态，具体任务的执行由提供该任务的能力包决定。内容后台任务期间，同一插件的请求通过实例锁等待，其他宿主请求可继续运行。后台接口和任务页区分本轮实际执行次数 `attemptCount` 与手动重试次数 `retryCount`。
- `Content_RegisterJob` 在包启动时声明任务处理函数和后台操作授权。`Content_EnqueueJob` 在内容事务内入队，活动任务按类型及去重键合并。每个插件每次轮询领取一项，超时租约可重新领取，执行失败最多自动尝试三次。处理函数应允许重复执行。
- `sharedRouteRules` 将独立的路由规则模块加入生成包。提供者在启动时通过 `RouteRules_AddProvider` 提供规则类型、默认配置和 C 处理函数。装配顺序沿用包的启动顺序，待所有提供者登记后准备共享路由。固定链接、重定向和静态化可共用这份存储契约。
- `categoryProvider` 为模型启用栏目归属。每个模型可声明一个栏目提供者。核心维护内容的 `category_id`，为列表与计数绑定栏目条件，并提供按更新时间读取公开栏目内容的索引查询。栏目表、层级、关联维护和后台管理由能力包提供。
- `publicRead` 为模型声明一个公开读取策略。`predicate` 是接收 SQLite 参数字符串并返回 ` AND ...` 字面量的 C 宏，`reader` 是请求级类型。`initialize` 采用 `void (Reader*, XS_RequestObject, xvalue*)`，请求与会话仅在同步查询期间借用。`prepare` 采用 `bool (sqlite3*)`，在核心准备 SQL 前注册包所需的 SQLite 函数。`describe` 可用 `bool (xvalue*, Reader*)` 填充详情数据，后台读取时 `Reader*` 为空。SQLite 函数通过 `CONTENT_PUBLIC_READER_TYPE` 获取请求级对象。该策略直接编译进公开详情、列表、总数和栏目内容查询。包可用 `Content_CanReadPublic` 检查关联内容，公开响应针对该策略禁用共享缓存。
- 包自己的公开列表可在启动时用 `Content_PreparePublicQuery` 准备 SQL。声明的查询前缀保留 `content_item` 表名，核心插入发布状态与阅读权限条件，后缀负责排序和分页。`Content_PreparePublicContentQuery` 与 `Content_CollectPublicItems` 同时复用模型公开列表的字段投影。`Content_RunPublicQuery` 每次查询绑定一次请求身份并调用一次取数函数，结束后复用已准备的语句。
- `Content_PreparePublishedProjection` 可从包的关系索引出发连接 `content_item`，在模型的公开列表投影后附加包字段。`Content_ReadPublicItem` 读取模型部分。后台已授权的调用方可关闭公开阅读策略，发布条件仍由核心统一应用。
- `Content_PublicTextColumn` 在包启动时按模型字段名解析允许公开的文本列。包可将列直接编入预编译 SQL。`Content_PrepareAdminPublishedItems` 和 `Content_ReadAdminItem` 供已授权的后台入口读取已发布记录的完整投影。
- `Content_ModelColumns` 提供生成时确定的物理列、字段可见性、可搜索标记和选项文字表达式。`Content_PrepareRankedItems` 在排序分页前应用公开阅读条件，只为该页构造模型字段投影。
- `Content_ReadPublicDetail` 复用核心已准备的详情查询和公开阅读策略，供只需详情投影的包使用。详情模板的 `documentTitle` 默认取正文标题，包的详情数据函数可以覆盖它。
- 声明详情键的构建提供 `Content_ReadPublicDetailKey` 和 `Content_RenderDetailKey`。包可以把查询参数或动态路由捕获交给同一套索引查询与页面渲染。

`content.audit-log` 的审计 C 源码、后台页面和 SQL 都位于该包目录。审计继续读取原表，新写入复用启动时准备好的 SQL。内容写入与变更记录共用事务，清理日志与记录清理任务共用事务。选择兼容生成器的模型仍可使用审计。

`content.category` 已采用原生装配，包含原后台栏目组件、栏目树与绑定管理、公开栏目接口和首页片段。首次迁移以现有有效绑定校准内容列，再补齐只有旧内容列的绑定。栏目移动在同一个事务或批量排序的单行保存点中更新根节点与后代路径。与原生审计同时启用时，栏目操作继续写入审计记录。

`content.access` 已采用原生装配。读取规则、密码处理和后台管理分别位于包自己的 C 源文件中，沿用 `content_access_rule` 与已有密码格式。内容规则优先于栏目规则，继承沿所在栏目向父级查找，最多 64 层。列表先校验可见性，再执行计数和分页。公共栏目统计继续隐藏内容总数。会员组和旧版付费声明从宿主会话读取，原生付费阅读也可通过计费插件的有效订单放行。`allowQueryReadLevel` 保留显式启用的调试功能。与原生审计同时启用时，规则变更和审计记录在同一私库事务内提交。

**按篇付费操作流程**

1. 启用 `billing`，在原生模型中启用 `content.access`，生成并启用或重载插件。为已发布内容或其栏目设置付费规则，`price` 以人民币分计。上线前核对历史规则的价格单位。价格必须为正才允许下单。
2. 单篇规则列表提供购买页链接。栏目继承的规则按文章购买，用 `/api/plugin/<插件标识>/access/checkout?contentId=42` 打开确认页。关闭详情页的模型拒绝新购买，已有订单仍可在自有前端通过 JSON 接口读取。
3. 自有前端先 GET `access/check?contentId=42`，再由会员确认并 POST `access/purchase`。请求体示例为 `{"contentId":42,"price":75,"operationId":"checkout.42.1"}`。同一会员每笔购买使用唯一操作号，网络重试复用原号。Cookie 登录须携带会员 CSRF 请求头。
4. 服务端核对当前有效规则和发布状态。75 分对应 750000 个计费微单位，只扣现金余额。扣款、订单、分摊、流水和回执变更在计费私库同一事务内提交。接口返回 `requestId` 和 `chargedMicros`。余额不足返回 402，价格或操作冲突返回 409，计费服务不可用返回 503。
5. 管理员按 `requestId` 通过既有计费退款流程操作。阅读时按会员、内容私库标识和文章 ID 查询有效订单，退款后该订单不再授予阅读权。再次购买使用新操作号。原有受信会员声明仍独立授权，`orderValidated` 表示通过计费回执获得授权。备份和恢复时应同步保留内容私库与计费私库。

`content.comment` 已采用原生装配。`comment.h`、C 源文件、审核组件、详情片段和 SQL 随生成版本部署。旧评论、审核记录、通知、原有时间戳与 `comment.view` 授权沿用。审核等写入在私库事务中增量维护总数和可见数，并同时记录通知和审计。公开计数接口读取存好的计数，列表使用已审核评论的排序索引。公开隐藏由评论所有者发起，会员使用宿主会话，访客使用提交时返回的 `hideToken`。早期缺少所有者凭据的评论由后台账号审核和隐藏。

`content.like` 沿用旧点赞记录及 `like.view` 授权。首次迁移从有效点赞记录修复计数，后续按状态增量更新。点赞与计数同事务写入，重复请求保持同一记录，取消接口的 `changed` 表示本次实际取消了有效点赞。会员模式使用宿主会话，IP 模式使用连接地址，Cookie 模式沿用前端已有的访客键。

`content.view-stat` 沿用旧累计计数、访问日志与 `view_stat.view` 授权。旧数字时间桶合并为 UTC 日期，后续在同一个事务中更新累计计数和当日计数。启用日志时，通过 `(content_id, visitor_key)` 主键查重，唯一访客窗口按秒配置。清理日志后仍保留最后访问索引中的访客键和时间，用于计算唯一访客。公开排行沿索引读取，在限制条数前应用内容可见性。后台可按批次清理旧日志或合并历史日统计，结果进入原生任务记录。

`content.tag` 与 `content.topic` 沿用旧标签、专题、绑定 ID 和后台授权。绑定与计数变更在同一私库事务中完成，内容删除同时清理关联。包在内容投影中生成有界的标签、专题数组和显示名称。公开内容查询与站点列表在 SQL 内同时应用关系筛选、发布状态和阅读权限。停用标签或专题后，其公开内容入口返回空列表。两包复用编译期关系实现，保留标签合并和专题顺序的独立接口与后台操作。

`content.related` 保留关联表、手动关系 ID 和后台入口。公开接口与详情页共用 `relatedList`，SQL 先应用目标内容的发布条件和阅读权限，再按权重、时间与 ID 取前几条。自动规则从栏目顺序索引读取候选，按共同标签和专题加权，内容与规则在同一事务中更新。预览只读，预览和重建默认使用该站点的 `ruleLimit`。批量重建保留这批上限之外的已有规则。只装相关推荐包时可以维护手动关系。

`content.seo` 使用内容字段的列投影、站点配置的模板与私库里的手工覆盖值生成有效元数据。模板在插件启动时解析，列表和详情通过 `content_id` 唯一索引连接覆盖记录。手工覆盖沿用旧记录 ID，并在正文修改后保留。旧站的 `/plugin/<xid>?id=<id>` 链接仍可打开详情。栏目 SEO 在栏目包启用时提供。启用固定链接时，SEO 可按 slug 使用同一个原生详情查询。

`content.slug` 默认使用原生装配。生成器直接使用模型的类型列，例如默认的 `f_slug`，或语义角色映射的列。旧 JSON 和 `slug_value` 在启动迁移中导入。切回兼容引擎时同步旧 JSON 和 `slug_value`。停用与重启包时继续使用同一内容列。

固定链接解析、详情和 SEO 共用公开阅读条件。共享模块载入已有规则，并把受支持的旧版前缀捕获格式转换为宿主模式。无法编译或相互冲突的旧规则保留原记录，后台显示编译诊断。原有 `route-rule` 后台入口可以查看、校验、保存、启停、排序以及重载。变更和批量修复先编译整组候选，SQLite 提交后发布到宿主，事务失败时保留原路由。批量修复会同时更新字段、历史、规则快照和任务记录。

`content.redirect` 沿用旧规则 ID、状态码和命中统计。规则表、公开查询、后台保存和导入分别由包目录里的 SQL 与 C 文件维护。固定链接与跳转包共用 URL 规则组件和路由发布流程。跳转前缀支持跨多段路径捕获。导入预览只读，确认时已通过校验的记录、审计和规则快照在同一个私库事务内提交。

公开命中使用一条预编译的按路径索引定位的 `UPDATE … RETURNING`，原子递增计数并返回目标。固定链接改名时，正文、历史和旧 URL 同事务更新。归属已知的历史跳转使用目标内容的发布与阅读策略。升级时，来源、目标和时间与固定链接历史吻合的旧规则恢复内容归属，其余旧规则继续按手工规则处理。

`content.sitemap` 保留站点地图、索引、RSS、robots、后台条目和任务接口。XML 直接读取固定列，沿更新时间和 ID 的排序索引取数，RSS 的摘要使用模型映射后的公开文本列。启用固定链接时使用当前规范地址。公开文档按匿名可见性筛选，分页和 RSS 上限在筛选后生效。

发布、编辑、删除和修复固定链接时，同一私库事务内更新对应条目和缓存版本。刷新预览只读。确认刷新按配置上限维护条目，并将完整输出发布到 `data/plugin_data/<xid>/sitemap/<生成时间>/`。SQLite 保留当前导出的版本，刷新任务、审计和条目同步提交。公开地址按内容版本和 TTL 复用内存缓存。启用阅读策略时，内容文档实时查询，导出文件留在插件私有目录。

能力包用自己的 SQL 修改正文或固定链接时，可在同一事务内调用 `Sitemap_SyncItem` 更新条目和缓存版本。外部直接写入私库时，内存缓存按配置的 TTL 到期。

`content.sensitive` 沿用旧词库、命中日志和后台入口，启动时补齐早期词库的分组列。词库写入与审计成功提交后，才切换预先编译好的内存匹配器。常规扫描逐字段读取借用文本，按等级、字典 ID 和模型字段顺序收集命中。子串、ASCII 词边界和中文宽松匹配均使用同一词库。`cjkLoose` 替换原始文本中包含跳过字符的命中区间。重叠时取最靠前的区间，同起点按词库优先级选择。

拦截只写拒绝记录。通过检测的正文和评论与命中日志一起提交，日志写入失败时回滚。转审核策略将计划发布的内容送入审核状态，只有发布和草稿两档的模型将其存成草稿。评论扫描由 `fields` 中的 `body` 选项启用。导入预览只读，批量确认失败时保留已生效的词库。

`content.search` 保留既有搜索接口、权重参数、搜索索引 ID 和后台重建任务。专用预编译查询优先用三字节倒排索引筛选候选。缺少三字节锚点的短词使用同一套匹配语义扫描索引记录。匹配器依次寻找字面片段，支持中文间隔匹配和字面量百分号、下划线。全文得分在分页前计算，只有当前页构造内容投影和 UTF-8 摘要。

后台可搜索已标记为可搜索的私有字段，公开查询使用独立字段投影，并在计数和分页前处理发布状态及阅读权限。保存、删除和显式固定链接修复在同一私库事务同步索引。兼容版写入标记旧索引待更新，原生插件启动时按当前模型校准。手动批次重建保留其他记录的可用索引，任务、审计和本批索引同步提交。

`content.form` 沿用表单定义、提交记录、通知和原有接口。公开提交从数据库读取表单归属与配置版本，核对绑定内容的发布与阅读权限。字段类型、选项和正则随配置版本编译，并在插件实例内复用。保存或从兼容版更新结构时，SQLite 递增配置版本。IP 限流按连接地址查询时间窗口索引，取足以判断是否超额的行数。提交、站内通知和已完成的任务记录同步写入私库。

后台工作台保留字段设计、记录筛选、处理、统计、导出和通知重放。查看、管理和导出接口分别绑定 `form.view`、`form.manage` 和 `form.export`。从兼容版升级时，旧的自动基础权限记录让位于路由声明的命名权限。处理和重放的记录、通知、任务和审计在同一事务提交。

`content.import-export` 保留导入预检、分批确认、冲突模式、失败重放、导出分页、任务统计和下载。预检借用和正文写入相同的字段绑定，返回类型化结果。确认导入逐行运行正文写入流程，正文、栏目、固定链接、搜索索引及审计随行回滚。成功行、批次报告及任务在同一次提交中保存。

导出只从模型声明的列读取选定字段，并保留 ID、状态、草稿及适用的栏目元数据。插件启动时准备全字段查询，重复使用的字段组合复用对应的预编译语句。暂存原始字节与任务保存在插件私库，旧版暂存文件迁到私有目录。已有暂存任务和新任务均通过具备导入权限的后台下载接口读取。

`content.media` 保留原有媒体 ID、引用 ID、图像元数据、后台列表与删除保护。内容写入和引用增删同事务提交，未变动的引用保留 ID 和创建时间，省略引用字段的编辑保留原引用。封面和正文引用由模型的可编辑字段输入，公开内容列表与详情通过有索引的引用查询构造 `mediaList` 和封面变量。

公开媒体接口先按发布状态和阅读权限过滤已引用资源，再应用列表上限。公开引用数只统计检查上限内可读的引用，管理端保留完整引用数。停用的资源从公开内容投影移除。媒体包只管理资源登记和引用，附件上传与文件访问仍经过宿主接口。本地插件静态图片根据 PNG、GIF 或 JPEG 文件头校验尺寸，无需读取文件正文。

`content.revision` 沿用旧修订 ID、版本号、历史载荷和后台入口。保存和导入在内容事务内从已写入的类型列记录快照。保留策略沿内容与版本索引找最近版本，达到上限后删除更早的历史。差异读取历史载荷和生成时的字段选项，可显示数值、布尔、选项、时间和关联标签。版本列表只读取摘要列。

恢复先检查命名权限与模型写入权限，再用原生内容流程写入快照。正文、栏目、固定链接、媒体引用、搜索索引、审计与新修订随同提交。恢复预览只读取当前模型行和源版本。

`content.workflow` 沿用审核日志、通知、操作者和指派记录。提交、审批、驳回、发布、下线和计划发布按动作检查命名权限。审批次数以当前审核轮次为界，配置不同审核人后，同一人无法重复通过。待办列表包含等待审批的内容。

按顺序审核时，打开状态流并在审核流程配置中填写 `reviewStages`，例如 `"12,27"`。支持 1 至 10 个不同的正整数管理员 ID。管理员仍需具有审核权限。提交后自动指派给首位审核人，每次通过后指派下一人，末位通过即发布。只有当前指派人可审批或驳回。审核中变更顺序后，如果已有日志和新顺序不符，应回到草稿重新提交。

该选项仅适用于原生引擎，覆盖次数型配置。启用时普通保存只能写入草稿或离线状态，直接发布和计划发布均受限。切换前先处理旧队列中的定时任务。留空则使用原有审批次数和定时发布逻辑。

工作流用生成期启用的 `stateWrites` 入口预编译状态更新。普通流转只写状态、草稿标记和时间，计划发布可额外写模型声明的发布时间字段。搜索、推荐、站点地图与审核日志、通知、审计随同写入事务提交。已有模型字段上的定时内容由草稿时间索引选出，无独立发布时间字段的模型使用插件私库中的定时表。

每代宿主首次注册周期任务后启用一个独立线程，每秒检查到期回调，按顺序执行。普通回调与请求串行，隔离回调只锁定对应插件实例。所有周期任务移除后线程休眠，宿主退出时等待线程结束。工作流默认每 60 秒查询一次索引，`schedulePollSeconds` 可设为 0 以仅保留手动发布。无到期内容时自动检查只读。从宿主卸载插件会移除回调，重新启用后可处理已到期的旧任务。每批成功发布的内容与任务台账同一笔提交。

`content.static` 从匿名公开详情投影渲染 xrt 模板。生成的 HTML 以 SHA-256 命名，保存在 `data/plugin_data/<xid>/static-artifacts/`。发布、任务和审计使用同一笔私库事务，提交的产物记录接通原有的 `/plugin-static/<xid>/…` URL。读取通过路径索引定位产物，并核对内容当前的发布状态与匿名访问权限。受限内容显示带 `noindex` 的壳页面，后台和公开预览使用各自的权限。

内容提交后执行自动生成，回滚的内容不会启动生成。清理先撤下 URL 和产物记录，再删除无引用的私有文件。规则路径同步进入统一路由规则台账。升级时按现有产物 ID 和 URL 用当前公开字段重建文件，保留规则、任务及产物历史。

启用 `backgroundPublish` 后，自动生成任务与内容修改一并提交。后台按当前内容和规则生成，旧版本在写入时即失效。博客方案默认启用该选项，已有模型可在静态化选项中切换。

原有公开目录中的静态文件在宿主批准版本后归档到 `data/plugin_data/<xid>/static-legacy/`。原生版和兼容版都通过原 URL 检查当前访问权限。原生版将内容、栏目及下级栏目的访问规则变更和受影响的静态页刷新标记一起提交。后台分批按当前权限重新生成，保留原 URL。切回兼容版后，正文变更使已有快照失效，重新启用原生版时用当前数据重建。

旧模板的 `@@字段_html@@` 标记和 xrt 的 `{{#static_html:'字段'}}` 都从公开详情投影读取字段。Markdown 按模型的编辑器类型渲染，富文本保留 HTML，普通文本转义。字段分组只渲染当前公开投影中存在的字段，旧模板仍可调用 xrt 的 `form` 扩展。

## 验证

```powershell
python tests/content_core_e2e.py
python tests/content_native_packs_e2e.py
python tests/content_native_audit_e2e.py
python tests/content_native_audit_bench.py
python tests/content_native_category_e2e.py
python tests/content_native_category_bench.py
python tests/content_native_access_e2e.py
python tests/content_native_access_bench.py
python tests/content_native_comment_e2e.py
python tests/content_native_comment_bench.py
python tests/content_native_metrics_e2e.py
python tests/content_native_metrics_bench.py
python tests/content_native_taxonomy_e2e.py
python tests/content_native_taxonomy_bench.py
python tests/content_native_related_e2e.py
python tests/content_native_related_bench.py
python tests/content_native_seo_e2e.py
python tests/content_native_seo_bench.py
python tests/content_native_slug_e2e.py
python tests/content_native_slug_bench.py
python tests/content_native_redirect_e2e.py
python tests/content_native_redirect_bench.py
python tests/content_native_sitemap_e2e.py
python tests/content_native_sitemap_bench.py
python tests/content_native_sensitive_e2e.py
python tests/content_native_sensitive_bench.py
python tests/content_native_search_e2e.py
python tests/content_native_search_bench.py
python tests/content_native_form_e2e.py
python tests/content_native_form_bench.py
python tests/content_native_transfer_e2e.py
python tests/content_native_transfer_bench.py
python tests/content_native_media_e2e.py
python tests/content_native_media_bench.py
python tests/content_native_revision_e2e.py
python tests/content_native_revision_bench.py
python tests/content_native_workflow_e2e.py
python tests/content_native_workflow_bench.py
python tests/content_native_static_e2e.py
python tests/content_native_site_e2e.py
python tests/content_native_static_bench.py
python tests/content_native_all_packs_e2e.py
python tests/plugin_dynamic_group_e2e.py
python tests/content_core_bench.py
python tests/content_fullchain_e2e.py
python tests/mainline_recovery_e2e.py
```

基准通过隔离 xs 插件比较生成 C 和同等手写 C。两者使用相同的 SQLite 查询、同一批 10,000 行数据及相同的 `xvalue` 输出。测试核对 VM 步数、全表扫描步数和重编译次数，另测同一手写实现逐次重新准备 SQL 的开销。该基准测量详情查询和构造 `xvalue`，HTTP、HTML 渲染和旧能力包流程分别由回归测试覆盖。

互动统计基准比较已有点赞记录的事务切换，以及从 20,000 条内容和计数中按索引读取 20 条可见排行记录。点赞基准在隔离私库使用内存日志并关闭磁盘同步，计时包含事务和 SQL 执行。排行基准包括内容可见性、按索引取数和构造 `xvalue`。两项均核对 SQLite VM 步数和语句重编译次数。

标签与专题基准从 10,000 条内容中执行详情查询，每条内容包含三个标签与两个专题。生成路径与手写路径使用相同的 SQL 投影和 `xvalue` 映射，核对输出、SQLite VM 步数、全表扫描、临时排序和语句重编译。

相关推荐基准使用 20,000 篇内容和 12,000 条关系，在相同的输出映射下比较生成 SQL 和独立手写 SQL 的前十条推荐读取。样本交错执行两条路径并核对结果、SQLite VM 步数、全表扫描、临时排序和语句重编译。权限过滤、规则写入和 HTML 使用集成用例验证。

SEO 基准从 20,000 篇内容中读取每页 10 条内容及其 SEO 元数据。在相同的 C 投影下比较生成和手写的预编译 SQL，核对输出、SQLite VM 步数、索引推进、临时排序与重编译。页面 HTML、旧记录和发布权限使用集成用例验证。

固定链接基准从 20,000 篇内容中按 slug 读取公开解析结果，用同一 C 字段映射比较生成查询和手写查询。测试记录命中及草稿过滤的 VM 步数，并核对使用的索引、扫描、排序和语句重编译。

跳转基准从 20,000 条规则中按来源路径更新命中并构造 `Location` 响应头。两条路径各在一个随后回滚的事务中计时，核对 SQLite VM 步数、索引、扫描、排序和语句重编译。实际提交后的计数、HTTP 301/302 与访问权限由集成用例验证。

站点地图基准在 30,000 篇内容上比较预编译的生成查询与手写查询，分别构造每页 5,000 条的 XML 和每份 1,000 条的 RSS。两条路径使用同一 C 输出函数，核对输出字节、SQLite VM 步数、索引推进、排序和重编译。公开权限、TTL、刷新和导出回滚由集成用例验证。

敏感词基准用 20,000 条规则扫描 64 KiB 字段，分别比较无命中和少量命中。生成插件和手写 C 使用相同的紧凑词库，核对排序后的命中和扫描期间的数据库活动。导入、拦截、替换、审核及事务回滚由端到端用例验证。

搜索基准从 20,000 篇内容中查询命中 5 篇的双词条件，取前三篇并构造结果。比较生成的倒排索引查询、等价手写预编译查询和遍历候选的查询。三路共用排名及结果映射，核对输出、SQLite VM 步数、排序和语句重编译。

表单基准在 50,000 条历史提交上执行内容绑定校验、IP 限流、字段校验、提交写入及通知任务写入。预热后比较生成插件和等价手写预编译 C，核对三张表的字段、包内 SQL VM 步数和语句重编译。计时从已解析的请求开始，隔离私库使用内存日志并关闭磁盘同步，每次在同一事务中写入后回滚。HTTP 和持久化提交由集成用例覆盖。

导出基准在 18,000 篇含长正文的内容上按页读取标题与数值字段，比较预热后的字段组合查询与手写预编译 C。两条路径均统计可导出行数并构造 20 条结果，核对输出和 SQLite VM 步数，并检查生成语句的投影和重编译次数。导入基准在同一私库比较 50 行批次的预编译内容写入与等价手写 C，使用内存日志并在每批写入后回滚。HTTP、作业写入和包联动由集成用例覆盖。

媒体基准在 20,000 个资源和 40,000 条引用上构造 20 条公开列表结果，最近的 25 个资源只链接草稿。生成查询和手写预编译 C 使用相同的字段映射，核对可见结果、引用数、SQLite VM 步数、排序与重编译。

修订基准在 20,000 条历史版本上，从类型化记录构造快照，追加版本并执行每篇保留 8 个版本的规则。生成包与独立手写 C 都在内存日志下执行，核对留存版本、SQLite VM 步数、排序和重编译。真实内容写入和恢复由端到端测试覆盖。

工作流基准比较通过审批时的内容状态更新、审核记录和通知写入。静态化基准在 20,000 条产物记录中按 URL 查询已发布产物并读取私有文件，核对生成代码与手写 C 的输出字节和 SQLite VM 步数。HTTP、权限变化与模板生成由端到端用例覆盖。

宿主提供 `XAdmin_PrepareDynamicRouteGroup`、`XAdmin_CommitDynamicRouteGroup` 和 `XAdmin_ReleaseDynamicRouteGroup`。同一插件可独立替换多个组。编译失败或候选过期时保留当前匹配器，卸载按插件实例移除全部路由。静态路由优先，动态规则中较小的优先级数值先匹配。

新生成的原生内容插件通过 `XAdmin_CommitDynamicRouteGroupWithDB` 保存规则。宿主先检查整组路由登记，随后提交插件私库，再提交主库并切换匹配器。登记被拒绝时，私库中的规则、重定向和 slug 修复一并回滚。两库各自提交，若在私库提交后发生断电或主库最终提交失败，需要在数据库恢复后重新加载插件，从私库重建路由。已有生成包仍可使用原接口，重新生成并加载后才会采用新流程。

隔离测试默认在 `tests/.runtime` 创建站点。可通过 `XADMIN_TEST_RUNTIME_ROOT` 将测试站点放在另一块盘，代码和生成器输入仍取自当前仓库。

## 运营功能

- 顺序审核启用后，具有发布或工作流管理权限的管理员可以使用 `transfer` 将当前步骤转交给其他具有审核权限的管理员，填写 `assigneeId` 与原因。已通过的步骤仍有效，已审批人和后续审核人不能接手。使用 `remind` 向当前处理人增加站内通知。两种动作都记录流转日志。
- 购买页“我的购阅记录”使用会员身份查询当前内容私库的订单。GET `access/orders?page=1` 每页 20 条，包含已结算和已退款记录。
- 搜索包在列表页输入框提供延迟 220 毫秒的标题建议。GET `search/suggest?q=关键词` 沿用公开查询的排序、栏目和阅读权限，只返回 ID 与标题，最多八项。
- 媒体管理页“检查媒体引用与重复来源”使用 `media/health` 汇总重复附件或地址、失效引用、未引用资源数量和字节数。未引用列表展示最近 50 项，需要核对站外链接后再决定是否删除。

## 端到端回归

- `python -B -X utf8 tools/check_release.py --worktree` 用发布白名单快照和临时数据库执行完整回归。
- `python -B -X utf8 tests/content_editor_browser.py` 使用本机 Node、Playwright 与 Chrome。非默认安装位置可配置 `CHROME_PATH`。测试覆盖预设、字段切换、JSON、修订、主题、跨栏目可见性、能力包装卸与浏览器购买。
- 设置环境变量 `XADMIN_BENCH_ROWS=1000000` 后运行 `python -B -X utf8 tools/check_release.py --worktree --test content_parallel_e2e.py`，可在两个独立模型各写入百万行测试数据，以八个客户端混合读取详情、游标翻页与写入。统计单位是操作，一次翻页操作包含两个请求。该结果不能代替生产环境持续负载测试。
