<section id="{{PLUGIN_DOM_ID_BASE}}">
  <h2>访问统计</h2>
  <p role="status"></p>
  <table class="layui-table"><caption>访问总览</caption><tbody data-stats></tbody></table>
  <table class="layui-table"><caption>访问排行</caption><thead><tr><th>内容 ID</th><th>访问次数</th><th>访客数</th></tr></thead><tbody data-counters></tbody></table>
  <table class="layui-table"><caption>日趋势</caption><thead><tr><th>日期</th><th>内容 ID</th><th>访问次数</th><th>访客数</th></tr></thead><tbody data-daily></tbody></table>
  <form data-log-filter><label>内容 ID <input type="number" min="1" name="contentId"></label><button class="layui-btn">查询访问日志</button></form>
  <table class="layui-table"><caption>访问日志</caption><thead><tr><th>内容 ID</th><th>访客</th><th>IP</th><th>来源</th></tr></thead><tbody data-logs></tbody></table>
  <form data-clean>
    <label>保留天数 <input name="keepDays" type="number" min="1" value="90" required></label>
    <label>本次清理上限 <input name="limit" type="number" min="1" max="10000" value="1000" required></label>
    <button class="layui-btn" type="submit">清理旧日志</button>
    <button class="layui-btn layui-btn-primary" type="button" data-fold>合并历史日统计</button>
  </form>
</section>
<script>
(() => {
  const root = document.getElementById('{{PLUGIN_DOM_ID_BASE}}');
  const api = '/admin/api/plugin/{{PLUGIN_XID}}/view/';
  const table = key => root.querySelector(`[data-${key}]`);
  const feedback = root.querySelector('[role=status]');
  async function request(path, payload) {
    const response = await fetch(api + path, payload ? {method: 'POST', headers: {'Content-Type': 'application/json'}, body: JSON.stringify(payload)} : {});
    const value = await response.json();
    if (!value.result) throw new Error(value.message);
    return value;
  }
  function render(target, records) {
    target.replaceChildren();
    for (const record of records) {
      const row = target.insertRow();
      for (const field of record) row.insertCell().textContent = field;
    }
  }
  async function refresh() {
    const params = new URLSearchParams(new FormData(table('log-filter')));
    const [stats, counters, daily, logs] = await Promise.all(['stats', 'counter/list', 'daily/list', 'log/list?' + params]
      .map(path => request(path).then(reply => reply.data)));
    render(table('stats'), [['访问次数', stats.totalViews], ['累计访客', stats.uniqueViews], ['现存日志', stats.logCount]]);
    render(table('counters'), counters.map(row => [row.contentId, row.viewCount, row.uniqueViewCount]));
    render(table('daily'), daily.map(row => [row.statDate, row.contentId, row.viewCount, row.uniqueViewCount]));
    render(table('logs'), logs.map(row => [row.contentId, row.visitorKey, row.ip, row.referer]));
  }
  async function run(path, payload) {
    try {
      const result = await request('task/' + path, payload);
      feedback.textContent = `已处理 ${result.processed} 条，任务 #${result.taskId}`;
      await refresh();
    } catch (error) { feedback.textContent = error.message; }
  }
  table('log-filter').addEventListener('submit', event => { event.preventDefault(); refresh().catch(error => { feedback.textContent = error.message; }); });
  table('clean').addEventListener('submit', event => {
    event.preventDefault();
    if (confirm('清理选定范围内的旧访问日志？')) run('clean', {keepDays: Number(event.target.elements.keepDays.value), limit: Number(event.target.elements.limit.value)});
  });
  table('fold').addEventListener('click', () => run('aggregate', {}));
  refresh().catch(error => { feedback.textContent = error.message; });
})();
</script>
