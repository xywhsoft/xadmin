<section id="{{PLUGIN_DOM_ID_BASE}}">
  <h2>点赞管理</h2>
  <p role="status"></p>
  <table class="layui-table"><caption>统计</caption><tbody data-stats></tbody></table>
  <table class="layui-table"><caption>点赞排行</caption><thead><tr><th>内容 ID</th><th>点赞数</th></tr></thead><tbody data-counters></tbody></table>
  <form><label>内容 ID <input name="contentId" type="number" min="1"></label><button class="layui-btn">查询记录</button></form>
  <table class="layui-table"><thead><tr><th>内容 ID</th><th>身份</th><th>IP</th><th>状态</th><th>操作</th></tr></thead><tbody data-records></tbody></table>
</section>
<script>
(() => {
  const root = document.getElementById('{{PLUGIN_DOM_ID_BASE}}');
  const api = '/admin/api/plugin/{{PLUGIN_XID}}/like/';
  const form = root.querySelector('form');
  const feedback = root.querySelector('[role=status]');
  async function request(path, body) {
    const response = await fetch(api + path, body ? {method: 'POST', headers: {'Content-Type': 'application/json'}, body: JSON.stringify(body)} : {});
    const value = await response.json();
    if (!value.result) throw new Error(value.message);
    return value.data;
  }
  function row(body, values) {
    const tr = body.insertRow();
    for (const value of values) tr.insertCell().textContent = value;
    return tr;
  }
  async function refresh() {
    const [stats, counters, records] = await Promise.all([request('stats'), request('counter/list'), request('list?' + new URLSearchParams(new FormData(form)))]);
    const totals = root.querySelector('[data-stats]');
    const rank = root.querySelector('[data-counters]');
    const history = root.querySelector('[data-records]');
    totals.replaceChildren();
    rank.replaceChildren();
    history.replaceChildren();
    for (const item of [['点赞总数', stats.totalLikes], ['最高点赞数', stats.maxLikes], ['已取消记录', stats.cancelledRecordCount]]) row(totals, item);
    for (const item of counters) row(rank, [item.contentId, item.likeCount]);
    for (const item of records) {
      const tr = row(history, [item.contentId, item.actorId || item.actorKey, item.ip, item.status ? '已点赞' : '已取消']);
      const button = document.createElement('button');
      button.textContent = item.status ? '取消' : '恢复';
      button.addEventListener('click', async () => {
        try { await request('status', {id: item.id, status: item.status ? 0 : 1}); await refresh(); }
        catch (error) { feedback.textContent = error.message; }
      });
      tr.insertCell().append(button);
    }
  }
  form.addEventListener('submit', event => { event.preventDefault(); refresh().catch(error => { feedback.textContent = error.message; }); });
  refresh().catch(error => { feedback.textContent = error.message; });
})();
</script>
