<section id="{{PLUGIN_DOM_ID_BASE}}">
  <h2>固定链接</h2>
  <p role="status"></p>
  <form data-preview>
    <label>Slug <input name="slug" required></label>
    <label>排除内容 ID <input name="id" type="number" min="1"></label>
    <button>检查与预览</button>
  </form>
  <pre data-info></pre>
  <form data-history>
    <label>内容 ID <input name="contentId" type="number" min="1"></label>
    <label>旧 Slug <input name="oldSlug"></label>
    <label>新 Slug <input name="newSlug"></label>
    <button>筛选历史</button>
  </form>
  <table class="layui-table"><thead><tr><th>内容</th><th>旧 Slug</th><th>新 Slug</th><th>时间</th></tr></thead><tbody data-rows></tbody></table>
  <form data-repair>
    <label>起始 ID <input name="afterId" type="number" min="0" value="0"></label>
    <label>数量 <input name="limit" type="number" min="1" max="2000"></label>
    <button>预览修复</button><button type="button" data-confirm>应用修复</button>
  </form>
  <table class="layui-table"><thead><tr><th>内容</th><th>旧 Slug</th><th>拟用 Slug</th><th>操作</th></tr></thead><tbody data-plan></tbody></table>
  <section data-route-rule-panel data-xid="{{PLUGIN_XID}}"></section>
</section>
<script>
(() => {
  const root = document.getElementById('{{PLUGIN_DOM_ID_BASE}}');
  const api = '/admin/api/plugin/{{PLUGIN_XID}}/slug/';
  const panel = name => root.querySelector(`[data-${name}]`);
  const status = root.querySelector('[role=status]');
  async function request(path, body) {
    const response = await fetch(api + path, body ? {
      method: 'POST', headers: {'Content-Type': 'application/json'}, body: JSON.stringify(body)
    } : {});
    const payload = await response.json();
    if (!response.ok || !payload.result) throw new Error(payload.message || '操作失败');
    return payload.data;
  }
  function table(name, data, keys) {
    const body = panel(name);
    body.replaceChildren();
    for (const entry of data) {
      const row = body.insertRow();
      for (const key of keys) row.insertCell().textContent = entry[key] ?? '';
    }
  }
  const query = form => new URLSearchParams(new FormData(form)).toString();
  const report = error => { status.textContent = error.message; };
  async function history() {
    table('rows', await request('history?' + query(panel('history'))),
      ['contentId', 'oldSlug', 'newSlug', 'createTimeText']);
  }
  panel('history').onsubmit = event => { event.preventDefault(); history().catch(report); };
  panel('preview').onsubmit = async event => {
    event.preventDefault();
    try {
      const data = await request('preview?' + query(event.currentTarget));
      panel('info').textContent = [data.available ? '可用' : `与 #${data.conflictId} 冲突`, data.canonicalUrl, data.warning]
        .filter(Boolean).join('\n');
      status.textContent = '';
    } catch (error) { report(error); }
  };
  async function repair(confirm) {
    const form = new FormData(panel('repair'));
    const data = await request('repair', {confirm, afterId: Number(form.get('afterId')), limit: Number(form.get('limit'))});
    table('plan', data.rows, ['contentId', 'oldSlug', 'newSlug', 'action']);
    status.textContent = confirm ? `已保存 ${data.saved} 条，任务 #${data.taskId}` : `将修复 ${data.changed} 条`;
    if (confirm) await history();
  }
  panel('repair').onsubmit = event => { event.preventDefault(); repair(false).catch(report); };
  panel('confirm').onclick = () => { if (confirm('应用当前范围的修复？')) repair(true).catch(report); };
  history().catch(report);
})();
</script>
<script src="/plugin-static/{{PLUGIN_XID}}/content-packs/route-rules.js"></script>
