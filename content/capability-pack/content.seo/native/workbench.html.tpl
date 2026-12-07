<section id="{{PLUGIN_DOM_ID_BASE}}">
  <h2>SEO 管理</h2>
  <p role="status"></p>
  <form data-editor>
    <input type="hidden" name="id" value="0">
    <label>内容 ID <input name="contentId" type="number" min="1" required></label>
    <label>标题 <input name="seoTitle" maxlength="160"></label>
    <label>关键词 <input name="seoKeywords" maxlength="255"></label>
    <label>描述 <textarea name="seoDescription" maxlength="320"></textarea></label>
    <label>规范链接 <input name="canonical" maxlength="512"></label>
    <label>状态 <select name="status"><option value="1">启用</option><option value="0">停用</option></select></label>
    <button>保存</button><button type="reset">新建</button>
  </form>
  <table class="layui-table">
    <caption>内容元信息</caption>
    <thead><tr><th>内容</th><th>标题</th><th>关键词</th><th>规范链接</th><th>状态</th><th>操作</th></tr></thead>
    <tbody data-rows></tbody>
  </table>
  <form data-preview>
    <label>预览类型 <select name="kind"><option value="content">内容</option><option value="category">栏目</option></select></label>
    <label>ID <input name="id" type="number" min="1"></label>
    <label>Slug <input name="slug"></label>
    <button>预览</button>
  </form>
  <table class="layui-table"><caption>预览值</caption><tbody data-meta></tbody></table>
  <table class="layui-table"><caption>模板变量</caption><tbody data-variables></tbody></table>
  <details><summary>预览 JSON</summary><pre data-json></pre></details>
</section>
<script>
(() => {
  const root = document.getElementById('{{PLUGIN_DOM_ID_BASE}}');
  const publicApi = '/api/plugin/{{PLUGIN_XID}}';
  const adminApi = '/admin' + publicApi + '/seo';
  const panel = key => root.querySelector(`[data-${key}]`);
  const status = root.querySelector('[role=status]');
  const editor = panel('editor');

  async function request(path, payload) {
    const response = await fetch(path, payload ? {
      method: 'POST', headers: {'Content-Type': 'application/json'}, body: JSON.stringify(payload)
    } : {});
    const result = await response.json();
    if (!response.ok || !result.result) throw new Error(result.message || '操作失败');
    return result.data;
  }
  function button(text, action) {
    const element = document.createElement('button');
    element.type = 'button';
    element.textContent = text;
    element.addEventListener('click', action);
    return element;
  }
  function row(table, fields) {
    const element = table.insertRow();
    for (const field of fields) {
      const cell = element.insertCell();
      if (field instanceof Node) cell.append(field);
      else cell.textContent = field ?? '';
    }
  }
  const report = error => { status.textContent = error.message; };
  async function refresh() {
    const rows = await request(adminApi + '/list');
    panel('rows').replaceChildren();
    for (const entry of rows) {
      row(panel('rows'), [`#${entry.contentId} ${entry.contentTitle}`, entry.seoTitle, entry.seoKeywords, entry.canonical,
        entry.status ? '启用' : '停用',
        button('编辑', () => {
          for (const input of editor.elements) if (input.name) input.value = entry[input.name] ?? '';
        }),
        button('删除', async () => {
          if (!confirm('删除这条 SEO 元信息？')) return;
          try {
            await request(adminApi + '/delete', {id: entry.id});
            await refresh();
            status.textContent = '已删除';
          } catch (error) { report(error); }
        })]);
    }
  }
  editor.addEventListener('submit', async event => {
    event.preventDefault();
    const payload = Object.fromEntries(new FormData(editor));
    for (const key of ['id', 'contentId', 'status']) payload[key] = Number(payload[key]);
    try {
      await request(adminApi + '/save', payload);
      editor.reset();
      await refresh();
      status.textContent = '已保存';
    } catch (error) { report(error); }
  });
  panel('preview').addEventListener('submit', async event => {
    event.preventDefault();
    const form = new FormData(event.currentTarget);
    const category = form.get('kind') === 'category';
    const id = form.get('id'), slug = form.get('slug').trim();
    const query = new URLSearchParams(id ? {id} : {slug});
    for (const key of ['meta', 'variables']) panel(key).replaceChildren();
    panel('json').textContent = '';
    try {
      const result = await request(publicApi + (category ? '/category/detail?' : '/seo/meta?') + query);
      const meta = category ? result.seo : result;
      const {templateVariables: variables, ...output} = meta;
      const unresolved = new Set();
      for (const [name, value] of Object.entries(output)) {
        row(panel('meta'), [name, value]);
        for (const token of String(value).matchAll(/\{[a-z][a-z0-9_]*\}/gi)) unresolved.add(token[0]);
      }
      for (const [name, value] of Object.entries(variables || {})) row(panel('variables'), [`{${name}}`, value]);
      panel('json').textContent = JSON.stringify(meta, null, 2);
      status.textContent = unresolved.size ? '未解析的模板变量 ' + [...unresolved].join('、') : '预览已更新';
    } catch (error) { report(error); }
  });
  refresh().catch(report);
})();
</script>
