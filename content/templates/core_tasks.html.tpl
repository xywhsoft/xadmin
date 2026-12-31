<section id="content-tasks-{{PLUGIN_XID}}" class="layui-card" data-xid="{{PLUGIN_XID}}">
  <h2 class="layui-card-header">后台任务</h2>
  <div class="layui-card-body">
    <form data-filters>
      <label>任务类型 <input name="taskType"></label>
      <label>对象类型 <input name="targetType"></label>
      <label>状态 <select name="status"><option value="">全部</option><option value="2">已完成</option></select></label>
      <button class="layui-btn layui-btn-sm" type="submit">查询</button>
    </form>
    <table class="layui-table">
      <thead><tr><th>ID</th><th>任务</th><th>对象</th><th>进度</th><th>完成时间</th><th>详情</th></tr></thead>
      <tbody data-rows></tbody>
    </table>
    <p data-status role="status"></p>
    <pre data-output hidden></pre>
  </div>
</section>
<script>
(function () {
  const page = document.getElementById('content-tasks-{{PLUGIN_XID}}');
  if (!page) return;
  const api = '/admin/api/plugin/' + encodeURIComponent(page.dataset.xid) + '/task/';
  const form = page.querySelector('[data-filters]');
  const rows = page.querySelector('[data-rows]');
  const status = page.querySelector('[data-status]');
  const output = page.querySelector('[data-output]');

  async function read(path) {
    const response = await fetch(api + path);
    const result = await response.json();
    if (!response.ok || !result.result) throw new Error(result.message || '请求失败');
    return result;
  }
  async function show(id) {
    const result = await read('detail?id=' + id);
    output.textContent = JSON.stringify(result.rows[0] || {}, null, 2);
    output.hidden = false;
  }
  async function run(fn) {
    try { await fn(); }
    catch (error) { status.textContent = error.message; }
  }
  async function load() {
    const result = await read('list?summary=1&' + new URLSearchParams(new FormData(form)));
    rows.replaceChildren();
    for (const item of result.data) {
      const row = rows.insertRow();
      for (const value of [item.id, item.taskType, item.targetType + ' #' + item.targetId, item.progress + '%', item.finishTimeText])
        row.insertCell().textContent = value;
      const detail = document.createElement('button');
      detail.type = 'button';
      detail.textContent = '查看';
      detail.onclick = () => run(() => show(item.id));
      row.insertCell().append(detail);
    }
    status.textContent = result.data.length ? '显示 ' + result.data.length + ' 条任务' : '没有符合条件的任务';
  }
  form.onsubmit = (event) => { event.preventDefault(); run(load); };
  run(load);
})();
</script>
