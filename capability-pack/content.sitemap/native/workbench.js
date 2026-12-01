(() => {
  function mount(root) {
    const api = '/admin/api/plugin/' + encodeURIComponent(root.dataset.xid) + '/sitemap/';
    const panel = name => root.querySelector(`[data-${name}]`);
    const status = root.querySelector('[role=status]');
    const form = panel('refresh');
    const filters = panel('filter');
    const confirm = panel('confirm');
    let preview;
    let busy = false;

    async function request(path, method = 'GET') {
      const response = await fetch(api + path, {method});
      const payload = await response.json();
      if (!response.ok || !payload.result) throw new Error(payload.message || '操作失败');
      return payload;
    }

    async function run(operation) {
      if (busy) return;
      busy = true;
      status.textContent = '';
      try { await operation(); }
      catch (error) { status.textContent = error.message; }
      finally { busy = false; }
    }

    function table(name, values) {
      const rows = panel(name);
      rows.replaceChildren();
      for (const fields of values) {
        const row = rows.insertRow();
        for (const field of fields) row.insertCell().textContent = field ?? '';
      }
    }

    async function stats() {
      const {data} = await request('stats');
      table('summary', [['启用条目', data.enabledCount], ['停用条目', data.disabledCount],
        ['缓存', data.cacheDirty ? '待刷新' : data.cacheExpired ? '已过期' : '已生成'], ['缓存 TTL（秒）', data.cacheTtlSeconds]]);
      table('files', data.cacheFiles.map(file => [file.path, file.exists ? file.sizeBytes + ' 字节' : '未生成', file.updateTimeText]));
    }

    async function entries() {
      const query = new URLSearchParams(new FormData(filters));
      const {data} = await request('entry/list?' + query);
      table('entries', data.map(row => [row.contentId, row.title, row.loc, row.status]));
    }

    function clearPreview() {
      preview = undefined;
      confirm.disabled = true;
    }

    form.elements.limit.oninput = clearPreview;
    form.onsubmit = event => {
      event.preventDefault();
      run(async () => {
        clearPreview();
        const input = form.elements.limit.value;
        const {data} = await request('refresh-plan?' + new URLSearchParams({limit: input}));
        status.textContent = `符合公开条件 ${data.eligibleCount} 条，本次最多刷新 ${data.willRefreshRows} 条`;
        if (input === form.elements.limit.value) {
          preview = data.limit;
          form.elements.limit.max = data.maxRefreshRows;
          confirm.disabled = false;
        }
      });
    };
    confirm.onclick = () => run(async () => {
      if (preview === undefined) return;
      const limit = preview;
      clearPreview();
      const result = await request('refresh?' + new URLSearchParams({limit}), 'POST');
      await Promise.all([stats(), entries()]);
      status.textContent = `已刷新 ${result.saved} 条，任务 #${result.backgroundTaskId}`;
    });
    filters.onsubmit = event => { event.preventDefault(); run(entries); };
    run(() => Promise.all([stats(), entries()]));
  }

  for (const root of document.querySelectorAll('[data-sitemap-panel]:not([data-sitemap-ready])')) {
    root.dataset.sitemapReady = 'true';
    mount(root);
  }
})();
