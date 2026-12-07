(() => {
  function mount(root) {
    const api = '/admin/api/plugin/' + encodeURIComponent(root.dataset.xid) + '/redirect/';
    const panel = name => root.querySelector(`[data-${name}]`);
    const status = root.querySelector('[role=status]');
    const filters = panel('filter'), edit = panel('edit'), importer = panel('import');
    const previous = panel('prev'), next = panel('next'), confirmImport = panel('confirm');
    let page = 1;
    let preview = '';
    let busy = false;

    async function request(path, body) {
      const response = await fetch(api + path, body === undefined ? {} : {
        method: 'POST', headers: {'Content-Type': 'application/json'}, body: JSON.stringify(body)
      });
      const payload = await response.json();
      if (!response.ok || !payload.result) throw new Error(payload.routeRefreshError || payload.message || '操作失败');
      return payload;
    }

    async function run(action) {
      if (busy) return;
      busy = true;
      status.textContent = '';
      try { await action(); }
      catch (error) { status.textContent = error.message; }
      finally { busy = false; }
    }

    function button(label, action) {
      const control = document.createElement('button');
      control.type = 'button';
      control.textContent = label;
      control.onclick = action;
      return control;
    }

    async function list(newPage = page) {
      const query = new URLSearchParams(new FormData(filters));
      query.set('page', newPage);
      const {data, count, pageSize} = await request('list?' + query);
      if (!data.length && newPage > 1) return list(Math.max(1, Math.ceil(count / pageSize)));
      page = newPage;
      previous.disabled = page <= 1;
      next.disabled = page * pageSize >= count;
      panel('page').textContent = `第 ${page} 页，共 ${count} 条`;
      const rows = panel('rules');
      rows.replaceChildren();
      for (const rule of data) {
        const row = rows.insertRow();
        for (const value of [rule.sourcePath, rule.targetUrl, rule.statusCode, rule.status ? '启用' : '停用',
          rule.hitCount, rule.lastHitTimeText]) row.insertCell().textContent = value;
        row.insertCell().append(button('编辑', () => {
          for (const field of ['id', 'sourcePath', 'targetUrl', 'statusCode', 'status']) edit.elements[field].value = rule[field];
          edit.elements.sourcePath.focus();
        }), button('删除', () => {
          if (!window.confirm('删除 ' + rule.sourcePath + '？')) return;
          run(async () => { await request('delete', {id: rule.id}); await list(); });
        }));
      }
    }

    filters.onsubmit = event => { event.preventDefault(); run(() => list(1)); };
    previous.onclick = () => run(() => list(page - 1));
    next.onclick = () => run(() => list(page + 1));
    edit.onsubmit = event => {
      event.preventDefault();
      run(async () => {
        const body = Object.fromEntries(new FormData(edit));
        for (const field of ['id', 'statusCode', 'status']) body[field] = Number(body[field]);
        const saved = await request('save', body);
        edit.reset();
        await list();
        status.textContent = saved.warning || `已保存规则 #${saved.id}`;
      });
    };
    async function importRules(confirm) {
      const text = importer.elements.items.value;
      if (confirm && text !== preview) return;
      const result = await request('import', {items: JSON.parse(text), confirm});
      const rows = panel('report');
      rows.replaceChildren();
      for (const entry of result.data) {
        const row = rows.insertRow();
        for (const key of ['rowIndex', 'sourcePath', 'targetUrl', 'message', 'warning']) {
          row.insertCell().textContent = entry[key] ?? '';
        }
      }
      preview = !confirm && result.valid && text === importer.elements.items.value ? text : '';
      confirmImport.disabled = !preview;
      status.textContent = confirm ? `已导入 ${result.saved} 条，${result.failed} 条未通过` : `可导入 ${result.valid} 条`;
      if (confirm) await list(1);
    }
    importer.elements.items.oninput = () => { preview = ''; confirmImport.disabled = true; };
    importer.onsubmit = event => { event.preventDefault(); run(() => importRules(false)); };
    confirmImport.onclick = () => run(() => importRules(true));
    run(list);
  }

  for (const root of document.querySelectorAll('[data-redirect-panel]:not([data-redirect-ready])')) {
    root.dataset.redirectReady = 'true';
    mount(root);
  }
})();
