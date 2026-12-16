# xs/xrt 接口与运行时

当前 Windows 运行时由 xs `fdaf387` 构建，包含该提交锁定的 XRT 2.1.0（`99c6e755`）。核心、扩展原生实现和 TCC SDK 来自同一份源码快照。二进制校验值与来源见 [运行时锁](../tools/xs-runtime.lock.json)。

同步 HTTP 响应失败时，请求入口返回 `XS_HTTP_ERROR`，由 xs 关闭连接并停止处理后续流水线请求。异步路由仍以 `XS_TAKEOVER` 交接连接，使用各自的发送截止时间并负责关闭。

XRT 的 `xtime` 和 `xrtNow()` 使用公元 UTC 毫秒。内容主表的基础时间列直接使用该值，宿主主库等已有 Unix 微秒契约在各自边界做换算。JWT、会话过期和验证码的协议字段使用 Unix 秒。

`include/xadmin/time.h` 提供显式转换。`XAdmin_UnixNowUs()` 用于持久记录和已有业务时间计算，`XAdmin_TimeFromUnixUs()` 用于旧记录的日期显示。xrt 日期格式化和本地日期 API 接收原生 `xtime`。腾讯短信签名的 timestamp 用 `xrtTimeUnix()` 转成 Unix 秒。文件元数据同样使用原生 `xtime`。文件列表按业务单位换算，HTTP `Last-Modified` 直接格式化为 GMT。

HTTP、TLS、异步回复和 SMTP 在一项操作内共享单调截止预算，每次底层调用传入剩余毫秒。已删除所有旧 `xdeadline`/`WaitUntil` 调用，计划任务条件等待和后台休眠也改为毫秒。WebSocket 的活跃判断使用单调时钟，不受系统日期校正影响。

插件 SDK 公开同一个时间头。原生和兼容引擎共享 `content_item`，用 `xrtNow()` 写入基础时间列。升级后的插件在启动事务内把旧 Unix 微秒记录除以 1000 并加上 XRT 的 Unix 纪元偏移。v1 的本地日历秒按旧纪元及部署时区还原为 XRT 毫秒。能力包自有表按各自的时间契约读写。

使用待发布的完整 xs 程序执行隔离回归：

```sh
python -B tools/check_release.py --worktree
python tests/identity_application_e2e.py --exe ./xs.exe --port 19087
python tests/stream_e2e.py --exe ./xs.exe --port 19085
python tests/stream_e2e.py --tls --exe ./xs.exe --port 19086
```

Linux 使用对应 ELF 路径。本次时间契约测试覆盖 Unix 纪元、负值向下取整、历史日期、真实当前时间和短单调预算；业务测试使用独立数据库，覆盖身份授权、CSRF、一次性回调、续期/撤销、插件重载、计划任务、异步回复及流式超时。没有运行压力或高负载测试。
