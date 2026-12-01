<section id="{{PLUGIN_DOM_ID_BASE}}">
  <h2>评论审核</h2>
  <p data-stats aria-live="polite"></p>
  <table class="layui-table"><caption>待审风险分布</caption><thead><tr><th>风险</th><th>分数区间</th><th>数量</th></tr></thead><tbody data-risk></tbody></table>
  <form data-queue-filter class="layui-form">
    <label>内容 ID <input type="number" min="1" name="contentId"></label>
    <label>昵称 <input name="authorName"></label>
    <label>正文 <input name="body"></label>
    <label>IP <input name="ip"></label>
    <button class="layui-btn">筛选</button>
    <button class="layui-btn layui-btn-primary" type="button" data-batch="1">批量通过</button>
    <button class="layui-btn layui-btn-primary" type="button" data-batch="2">批量驳回</button>
  </form>
  <p data-message role="status"></p>
  <table class="layui-table"><thead><tr><th>选择</th><th>内容</th><th>昵称</th><th>评论</th><th>风险</th><th>时间</th><th>操作</th></tr></thead><tbody data-queue></tbody></table>
  <h3>评论记录</h3>
  <form data-history-filter>
    <label>评论 ID <input type="number" min="1" name="commentId"></label>
    <label>审核动作 <input name="action"></label>
    <label>通知事件 <input name="event"></label>
    <button class="layui-btn layui-btn-primary">查询</button>
  </form>
  <table class="layui-table"><caption>审核日志</caption><thead><tr><th>ID</th><th>评论</th><th>动作</th><th>操作人</th><th>时间</th></tr></thead><tbody data-audit></tbody></table>
  <table class="layui-table"><caption>通知</caption><thead><tr><th>ID</th><th>评论</th><th>事件</th><th>标题</th><th>时间</th></tr></thead><tbody data-notify></tbody></table>
</section>
<script>
(() => {
  const root = document.getElementById('{{PLUGIN_DOM_ID_BASE}}');
  const api = '/admin/api/plugin/{{PLUGIN_XID}}/comment/';
  const view = key => root.querySelector(`[data-${key}]`);
  const message = view('message');
  async function get(path, params) {
    const query = params ? '?' + new URLSearchParams(params).toString() : '';
    const response = await fetch(api + path + query);
    const result = await response.json();
    if (!response.ok || !result.result) throw new Error(result.message || '读取失败');
    return result.data;
  }
  async function post(path, body) {
    const response = await fetch(api + path, {method: 'POST', headers: {'Content-Type': 'application/json'}, body: JSON.stringify(body)});
    const result = await response.json();
    if (!response.ok || !result.result) throw new Error(result.message || '操作失败');
    return result;
  }
  function row(body, cells) {
    const item = body.insertRow();
    for (const value of cells) item.insertCell().textContent = value;
    return item;
  }
  function action(label, callback) {
    const button = document.createElement('button');
    button.type = 'button';
    button.className = 'layui-btn layui-btn-xs';
    button.textContent = label;
    button.addEventListener('click', callback);
    return button;
  }
  async function refreshHistory() {
    const params = new FormData(view('history-filter'));
    const [audit, notifications] = await Promise.all([get('audit-log/list', params), get('notification/list', params)]);
    view('audit').replaceChildren();
    view('notify').replaceChildren();
    for (const item of audit) row(view('audit'), [item.id, item.commentId, item.action, item.operatorId, item.createTimeText]);
    for (const item of notifications) row(view('notify'), [item.id, item.commentId, item.event, item.title, item.createTimeText]);
  }
  async function refreshQueue() {
    const [queue, stats] = await Promise.all([get('moderation-queue', new FormData(view('queue-filter'))), get('moderation-stats')]);
    view('stats').textContent = `待审 ${stats.pendingCount}，通过 ${stats.approvedCount}，驳回 ${stats.rejectedCount}，隐藏 ${stats.hiddenCount}，删除 ${stats.deletedCount}`;
    const riskLabels = {normal: '正常', low: '低', medium: '中', high: '高'};
    view('risk').replaceChildren();
    for (const risk of stats.riskStats) row(view('risk'), [riskLabels[risk.bucket], `${risk.minScore}–${risk.maxScore}`, risk.count]);
    view('queue').replaceChildren();
    for (const item of queue) {
      const entry = row(view('queue'), ['', item.contentTitle || item.contentId, item.authorName, item.body, `${item.riskScore} ${item.riskFlags}`, item.createTimeText]);
      const selected = document.createElement('input');
      selected.type = 'checkbox';
      selected.value = item.id;
      selected.setAttribute('aria-label', '选择评论 ' + item.id);
      entry.cells[0].append(selected);
      const buttons = entry.insertCell();
      buttons.append(action('通过', () => update('status', {id: item.id, status: 1})),
        action('驳回', () => update('status', {id: item.id, status: 2})),
        action('隐藏', () => update('hide', {id: item.id})),
        action('删除', () => { if (confirm('删除这条评论？')) update('delete', {id: item.id}); }));
    }
  }
  async function update(path, body) {
    try {
      const result = await post(path, body);
      message.textContent = result.rows ? `已更新 ${result.updated} 条，失败 ${result.failed} 条` : '已更新';
      await Promise.all([refreshQueue(), refreshHistory()]);
    } catch (error) { message.textContent = error.message; }
  }
  for (const button of root.querySelectorAll('[data-batch]')) {
    button.addEventListener('click', () => {
      const ids = Array.from(view('queue').querySelectorAll('input:checked'), item => Number(item.value));
      if (ids.length) update('status-batch', {ids, status: Number(button.dataset.batch)});
    });
  }
  function refreshOnSubmit(form, refresh) {
    form.addEventListener('submit', event => {
      event.preventDefault();
      refresh().catch(error => { message.textContent = error.message; });
    });
  }
  refreshOnSubmit(view('queue-filter'), refreshQueue);
  refreshOnSubmit(view('history-filter'), refreshHistory);
  Promise.all([refreshQueue(), refreshHistory()]).catch(error => { message.textContent = error.message; });
})();
</script>
