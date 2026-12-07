# 数据目录与离线迁移

路径均相对于应用根目录（默认部署中与 `xs.json`、`wwwroot/` 同级）。新版使用以下位置；表中的旧路径仅用于识别需要迁移的已有站点。

| 旧位置 | 新版位置 | 内容 |
| --- | --- | --- |
| `db/` | `data/db/` | `main.db`、插件私库 `plugin/<xid>/`、数据库备份、`identity.json` 和默认 MFA 主密钥 `mfa.key` |
| `forms/` | `data/forms/` | 表单定义、字段类型和表单文件 |
| `install/` | `data/install/` | 安装资源，如 `init.sql`、`identity.example.json`、默认配置和表单模板 |
| `options/` | `data/options/` | `global.json` 等站点配置及 `plugin/<xid>.json` 插件配置 |
| `plugin_data/` | `data/plugin_data/` | 插件凭据、生成产物及其他私有文件 |

`install.lock` **留在应用根目录**，不移到 `data/`，也不应为迁移而删除。已有的 `data/uploads/`、`data/sched/` 不搬。`wwwroot/` 仍是公开静态目录；`data/` 不应对外直接开放。`plugin/`、`.live/`、`page/`、`template/` 和 `content/capability-pack/` 不属于这次搬迁。

## 已有站点升级

1. 停止 xs/xAdmin 和使用同一数据的其他进程，确认 SQLite 连接已关闭。在应用根目录运行迁移工具之前，备份旧目录、现有 `data/`、根目录 `install.lock` 和匹配的应用版本。将数据库及仍存在的 WAL 等伴随文件作为一组保全；不要在服务运行时只复制 `.db`。已启用 2FA 的站点还应备份原主密钥（包括环境变量指定的外部文件）。
2. 使用与新版匹配的 `tools/migrate_data_layout.py`。在应用根目录先运行不带选项的命令；**默认仅预览（dry-run），不改动文件**。核对来源与目标；发现冲突时先停下来确认哪份数据才是当前站点，不要覆盖或手工合并数据库。确认无误且所有数据使用者均已停止后，显式执行 `--apply --confirm-stopped`：

   ```powershell
   python tools/migrate_data_layout.py
   python tools/migrate_data_layout.py --apply --confirm-stopped
   ```

   Windows 也可使用 `--apply --check-windows-processes`，工具会检查已知服务进程名；它不能替代对其他程序和自动重启的人工确认。

3. 在启动新版前，确认搬迁成功、旧根路径已清除，`data/db/main.db`、原站点配置和插件数据都在新位置，`install.lock` 如原先存在则仍在根目录。检查服务账号能读取私有数据并写入需要写入的目录；如部署配置、脚本或环境变量仍硬编码旧路径，先更新它们。若迁移失败，保持停服，排查冲突或从配套备份恢复后再继续；不要用安装向导或新默认配置替代原站点数据。

启动、热重载和安装向导均**不会静默搬迁**这五个旧根路径。发现旧路径或 `.xadmin-data-layout-migration.lock` 时，新版会拒绝初始化，而不是回退读取旧路径或创建另一套数据。迁移工具若未能完整回滚会保留该标记；此时请保持停服，核对目录和备份，确认恢复完成后再清除标记。全新部署不需要运行布局迁移。

## 与其他迁移的边界

- `migrate_v1.py` 用于从归档 `dev/v1` 导入开发资产，不是存量站点的离线目录搬迁工具。历史导入记录见开发仓库的 `docs/migration.md`。
- [身份数据库迁移](identity-migrations.md)以及内容和插件的数据库迁移处理的是已定位数据库中的结构或业务数据，不会搬动这五个目录。
- [内容能力包规则](content-native-core.md)仍允许读取旧根目录 `capability-pack/` 中没有同名新版包的本地包；这项兼容不适用于站点数据目录。包内的 `migrations/` 或生成器迁移资源也与应用根目录的布局无关。
