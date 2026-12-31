(() => {
  function node(tag, text) {
    const element = document.createElement(tag);
    element.textContent = text ?? '';
    return element;
  }

  function table(columns, rows) {
    const element = node('table');
    element.className = 'layui-table';
    const head = element.createTHead().insertRow();
    for (const column of Object.values(columns)) head.append(node('th', column));
    const body = element.createTBody();
    for (const item of rows) {
      const row = body.insertRow();
      for (const key of Object.keys(columns)) {
        const value = item[key];
        row.append(node('td', value && typeof value === 'object' ? JSON.stringify(value) : value));
      }
    }
    return element;
  }

  function mount(root) {
    const base = '/admin/api/plugin/' + encodeURIComponent(root.dataset.xid) + '/import-export/';
    const input = name => root.querySelector('[data-' + name + ']');
    const status = root.querySelector('[role=status]'), output = input('result');
    const next = root.querySelector('[data-action=next]');
    let busy = false, nextOffset = 0;

    async function api(path, body) {
      const response = await fetch(base + path, body === undefined ? {} :
        {method: 'POST', headers: {'Content-Type': 'application/json'}, body: JSON.stringify(body)});
      if (!response.ok) throw new Error('请求失败（' + response.status + '）');
      const reply = await response.json();
      if (!reply.result) throw new Error(reply.message || '操作失败');
      return reply;
    }

    async function run(action) {
      if (busy) return;
      busy = true;
      status.textContent = '';
      try { await action(); }
      catch (error) { status.textContent = error.message; }
      finally { busy = false; }
    }

    const fields = () => input('fields').value.split(',').map(name => name.trim()).filter(Boolean);
    const link = (path, id, label) => {
      const element = node('a', label);
      element.href = base + path + '?id=' + encodeURIComponent(id);
      return element;
    };

    function report(value, ...content) {
      const raw = node('details');
      raw.append(node('summary', '查看 JSON'));
      raw.addEventListener('toggle', () => { if (raw.open) raw.append(node('pre', JSON.stringify(value, null, 2))); }, {once: true});
      output.replaceChildren(...content, raw);
    }

    function items() {
      const rows = JSON.parse(input('items').value || '[]');
      if (Array.isArray(rows)) return rows;
      if (Array.isArray(rows?.items)) return rows.items;
      throw new Error('请输入 JSON 数组');
    }

    async function imports(commit) {
      const rows = items();
      if (commit && !window.confirm('确认将这些内容导入当前站点？')) return;
      const size = Math.max(1, Math.min(1000, Number(input('batch').value) || 50));
      const chunks = [];
      const results = [];
      const request = {sourceName: input('source').value, fields: fields(), conflictMode: input('mode').value, confirm: commit};
      for (let start = 0; start < rows.length || start === 0; start += size) {
        const reply = await api('import/' + (commit ? 'commit' : 'preview'), {...request, items: rows.slice(start, start + size)});
        chunks.push(reply);
        results.push(...reply.data.map(row => ({...row, rowIndex: row.rowIndex + start})));
        report(chunks, table({jobId: '任务', totalCount: '总行数', successCount: '通过', failCount: '失败', jobStatus: '状态'}, chunks),
          table({rowIndex: '行', contentId: '内容 ID', message: '结果', data: '数据'}, results.slice(0, 100)));
      }
    }

    async function exports(offset) {
      const reply = await api('export/json', {fields: fields(), limit: Number(input('limit').value || 0), offset});
      nextOffset = reply.nextOffset;
      next.disabled = !reply.hasMore;
      const preview = reply.data.slice(0, 10);
      const columns = Object.fromEntries(Object.keys(preview[0] || {}).map(key => [key, key]));
      report(reply, node('p', '本片 ' + reply.exportedCount + ' 条，共 ' + reply.totalCount + ' 条'),
        link('export/download', reply.jobId, '下载本片 JSON'), table(columns, preview),
        node('p', '导出字段：' + reply.fieldPlan.exportedFields.join('、')));
    }

    async function jobs(type) {
      const query = new URLSearchParams({status: input('status-filter').value});
      const full = input('full-jobs');
      if (full && !full.checked) query.set('summary', '1');
      const reply = await api(type + '/jobs?' + query);
      const columns = {id: '任务 ID', status: '状态', totalCount: '条数', finishTimeText: '结束时间'};
      if (type === 'import') Object.assign(columns, {sourceName: '来源', successCount: '通过', failCount: '失败'});
      const rows = table(columns, reply.data);
      reply.data.forEach((item, index) => {
        const row = rows.tBodies[0].rows[index];
        if (type === 'export' && item.status === 'finished') row.insertCell().append(link('export/download', item.id, '下载'));
        if (type === 'import' && item.status === 'staged') row.insertCell().append(link('import/staged/download', item.id, '下载载荷'));
      });
      report(reply, rows);
    }

    const actions = {
      'field-plan': async () => {
        const {data} = await api('field-plan', {fields: fields()});
        report(data, ...[['可用', 'availableFields'], ['导出', 'exportedFields'], ['未知', 'ignoredFields']]
          .map(([label, key]) => node('p', label + '字段：' + (data[key].join('、') || '无'))));
      },
      stage: async () => {
        const reply = await api('import/stage', {sourceName: input('source').value, fields: fields(), items: items()});
        report(reply, node('p', '已暂存 ' + reply.bytes + ' 字节，任务 ' + reply.backgroundTaskId),
          link('import/staged/download', reply.jobId, '下载暂存载荷'));
      },
      preview: () => imports(false),
      commit: () => imports(true),
      replay: async () => {
        const reply = await api('import/replay', {id: Number(input('replay').value)});
        input('items').value = JSON.stringify(reply.items, null, 2);
        status.textContent = '已载入 ' + reply.failedCount + ' 条失败记录';
      },
      export: () => exports(Number(input('offset').value) || 0),
      next: () => exports(nextOffset),
      'import-jobs': () => jobs('import'),
      'export-jobs': () => jobs('export'),
      stats: async () => {
        const {data} = await api('stats');
        const cols = {status: '状态', jobCount: '任务数', totalCount: '行数', successCount: '通过', failCount: '失败'};
        report(data, node('h3', '导入统计'), table(cols, data.importStatus),
          node('h3', '导出统计'), table(cols, data.exportStatus), node('h3', '近期失败样本'),
          table({id: '任务 ID', sourceName: '来源', failCount: '失败行', finishTimeText: '结束时间'}, data.importFailureSamples));
      }
    };
    for (const button of root.querySelectorAll('[data-action]'))
      button.addEventListener('click', () => run(actions[button.dataset.action]));
    input('file').addEventListener('change', () => run(async () => {
      const file = input('file').files[0];
      if (file) input('items').value = await file.text();
    }));
  }

  for (const root of document.querySelectorAll('[data-transfer-workbench]:not([data-mounted])')) {
    root.dataset.mounted = '1';
    mount(root);
  }
})();
