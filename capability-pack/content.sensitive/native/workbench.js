(() => {
  function mount(root) {
    const xid = encodeURIComponent(root.dataset.xid);
    const admin = '/admin/api/plugin/' + xid;
    const api = admin + '/sensitive/';
    const panel = name => root.querySelector(`[data-${name}]`);
    const status = root.querySelector('[role=status]');
    const dictionary = panel('dictionary'), edit = panel('edit'), importer = panel('import');
    const previous = panel('prev'), next = panel('next'), confirmImport = panel('confirm');
    let page = 1;
    let preview;
    let busy = false;

    async function request(url, body) {
      const response = await fetch(url, body === undefined ? {} : {
        method: 'POST', headers: {'Content-Type': 'application/json'}, body: JSON.stringify(body)
      });
      const result = await response.json();
      if (!response.ok || !result.result) throw new Error(result.message || '操作失败');
      return result;
    }

    async function run(operation) {
      if (busy) return;
      busy = true;
      status.textContent = '';
      try { await operation(); }
      catch (error) { status.textContent = error.message; }
      finally { busy = false; }
    }

    function button(title, action) {
      const control = document.createElement('button');
      control.type = 'button';
      control.textContent = title;
      control.onclick = action;
      return control;
    }

    function table(name, rows, fields, actions) {
      const body = panel(name);
      body.replaceChildren();
      for (const entry of rows) {
        const row = body.insertRow();
        for (const field of fields) row.insertCell().textContent = entry[field] ?? '';
        if (actions) actions(row.insertCell(), entry);
      }
    }

    async function words(newPage = page) {
      const query = new URLSearchParams(new FormData(dictionary));
      query.set('pack', 'content.sensitive');
      query.set('page', newPage);
      const response = await request(admin + '/pack/list?' + query);
      page = newPage;
      previous.disabled = page <= 1;
      next.disabled = page * response.pageSize >= response.count;
      panel('page').textContent = `第 ${page} 页，共 ${response.count} 条`;
      table('words', response.data.map(word => ({...word, label: word.delete_time ? '已删除' : word.status ? '启用' : '停用'})),
        ['word', 'scope', 'group_key', 'level', 'replacement', 'label'], (cell, word) => {
          if (word.delete_time) return;
          cell.append(button('编辑', () => {
            for (const name of ['id', 'word', 'scope', 'level', 'replacement', 'status']) edit.elements[name].value = word[name];
            edit.elements.groupKey.value = word.group_key;
            edit.elements.word.focus();
          }), button('删除', () => {
            if (window.confirm('删除该词语？')) run(async () => { await request(api + 'word/delete', {id: word.id}); await words(); });
          }));
        });
    }

    previous.onclick = () => run(() => words(page - 1));
    next.onclick = () => run(() => words(page + 1));
    dictionary.onsubmit = event => { event.preventDefault(); run(() => words(1)); };
    edit.onsubmit = event => {
      event.preventDefault();
      run(async () => {
        const body = Object.fromEntries(new FormData(edit));
        for (const key of ['id', 'status', 'level']) body[key] = Number(body[key]);
        await request(api + 'word/save', body);
        edit.reset();
        await words();
        status.textContent = '已保存词语';
      });
    };

    function clearPreview() {
      preview = undefined;
      confirmImport.disabled = true;
    }
    importer.elements.items.oninput = clearPreview;
    async function importWords(confirm) {
      const text = importer.elements.items.value;
      if (confirm && text !== preview) return;
      clearPreview();
      const result = await request(api + 'word/import', {items: JSON.parse(text), confirm});
      table('import-result', result.data, ['word', 'scope', 'result', 'reason']);
      if (!confirm && text === importer.elements.items.value && result.itemCount > result.skippedCount) {
        preview = text;
        confirmImport.disabled = false;
      }
      if (confirm) await words(1);
      status.textContent = confirm ? `已导入 ${result.insertedCount} 条，跳过 ${result.skippedCount} 条` :
        `可导入 ${result.itemCount - result.skippedCount} 条`;
    }
    importer.onsubmit = event => { event.preventDefault(); run(() => importWords(false)); };
    confirmImport.onclick = () => run(() => importWords(true));

    const check = panel('check');
    check.onsubmit = event => {
      event.preventDefault();
      run(async () => {
        const field = check.elements.field.value;
        const response = await request('/api/plugin/' + xid + '/sensitive/check', {data: {[field]: check.elements.text.value}});
        table('check-result', response.hits, ['word', 'field', 'level', 'matchMode']);
        await logs();
        status.textContent = response.passed ? '检测通过' : `命中 ${response.hitCount} 条`;
      });
    };

    async function logs() {
      const query = new URLSearchParams(new FormData(panel('log-filter')));
      const [records, statistics] = await Promise.all([request(api + 'log/list?' + query), request(api + 'stats')]);
      const data = statistics.data;
      const summary = panel('summary');
      summary.replaceChildren();
      for (const [label, value] of [['启用词语', data.enabledWordCount], ['命中日志', data.hitLogCount],
        [`最近 ${data.recentDays} 天命中`, data.recentHitCount]]) {
        const dt = document.createElement('dt'), dd = document.createElement('dd');
        dt.textContent = label;
        dd.textContent = value;
        summary.append(dt, dd);
      }
      table('top-words', data.topWords, ['word', 'count']);
      table('top-groups', data.topGroups, ['groupKey', 'count']);
      table('logs', records.data, ['targetType', 'targetId', 'word', 'fieldName', 'action']);
    }
    panel('log-filter').onsubmit = event => { event.preventDefault(); run(logs); };
    panel('cleanup').onsubmit = event => {
      event.preventDefault();
      const body = Object.fromEntries(new FormData(event.currentTarget));
      if (window.confirm('按指定上限清理历史命中日志？')) run(async () => {
        const result = await request(api + 'log/cleanup', {keepDays: Number(body.keepDays), limit: Number(body.limit)});
        await logs();
        status.textContent = `已清理 ${result.deleted} 条日志`;
      });
    };
    run(() => Promise.all([words(), logs()]));
  }

  for (const root of document.querySelectorAll('[data-sensitive-panel]:not([data-sensitive-ready])')) {
    root.dataset.sensitiveReady = 'true';
    mount(root);
  }
})();
