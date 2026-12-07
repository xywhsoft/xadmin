(() => {
  function node(tag, text) {
    const element = document.createElement(tag);
    element.textContent = text ?? '';
    return element;
  }

  function button(label, action) {
    const element = node('button', label);
    element.type = 'button';
    element.addEventListener('click', action);
    return element;
  }

  function table(columns, data, actions) {
    const list = node('table');
    list.className = 'layui-table';
    const header = list.createTHead().insertRow();
    for (const label of Object.values(columns)) header.append(node('th', label));
    if (actions) header.append(node('th', '操作'));
    const body = list.createTBody();
    for (const item of data) {
      const row = body.insertRow();
      for (const name of Object.keys(columns)) row.append(node('td', item[name]));
      if (actions) row.insertCell().append(...actions(item));
    }
    return list;
  }

  function mount(root) {
    const api = '/admin/api/plugin/' + encodeURIComponent(root.dataset.xid) + '/revision/';
    const form = root.querySelector('[data-filter]');
    const list = root.querySelector('[data-list]'), output = root.querySelector('[data-result]');
    const status = root.querySelector('[role=status]');
    let busy = false;

    async function request(path, body) {
      const res = await fetch(api + path, body === undefined ? {} :
        {method: 'POST', headers: {'Content-Type': 'application/json'}, body: JSON.stringify(body)});
      if (!res.ok) throw new Error('请求失败（' + res.status + '）');
      const data = await res.json();
      if (!data.result) throw new Error(data.message || '操作失败');
      return data;
    }

    async function run(action) {
      if (busy) return;
      busy = true;
      status.textContent = '';
      try { await action(); }
      catch (error) { status.textContent = error.message; }
      finally { busy = false; }
    }

    function report(data, ...body) {
      const details = node('details');
      details.append(node('summary', '查看 JSON'));
      details.addEventListener('toggle', () => {
        if (details.open) details.append(node('pre', JSON.stringify(data, null, 2)));
      }, {once: true});
      output.replaceChildren(...body, details);
    }

    function diffRows(changes) {
      const labels = change => ({
        ...change,
        before: change.beforeLabel ?? change.beforeTimeText ?? change.before,
        after: change.afterLabel ?? change.afterTimeText ?? change.after,
        delta: change.numberDelta === undefined ? '' : String(change.numberDelta),
      });
      return table({title: '字段', diffMode: '类型', before: '原值', after: '新值', delta: '差值'}, changes.map(labels));
    }

    async function comparison(id, preview) {
      const {data} = await request((preview ? 'restore-preview' : 'diff') + '?id=' + encodeURIComponent(id));
      const title = preview ? '恢复预览' : '版本差异';
      const body = [node('h3', title), node('p', '变更字段 ' + data.changeCount + ' 个'), diffRows(data.changes)];
      if (preview) body.push(button('恢复到此版本', () => {
        if (window.confirm('确认恢复内容 ' + data.contentId + '？')) run(async () => {
          const restored = await request('restore', {id});
          report(restored, table({revisionId: '来源版本', contentId: '内容 ID', title: '标题',
            status: '状态', categoryId: '栏目 ID', isDraft: '草稿'}, [restored]));
          await refresh();
          status.textContent = '恢复已保存为新版本';
        });
      }));
      report(data, ...body);
    }

    async function refresh() {
      const params = new URLSearchParams();
      for (const [name, value] of new FormData(form)) if (value !== '') params.set(name, value);
      const {data} = await request('list?' + params);
      list.replaceChildren(table({id: '记录 ID', contentId: '内容 ID', revisionNo: '版本', title: '标题',
        action: '操作', operatorId: '操作人 ID', status: '状态', createTimeText: '创建时间'}, data, item => [
        button('快照', () => run(async () => {
          const row = (await request('detail?id=' + encodeURIComponent(item.id))).data;
          report(row, node('h3', row.title), node('p', '版本 ' + row.revisionNo));
        })),
        button('差异', () => run(() => comparison(item.id, false))),
        button('恢复预览', () => run(() => comparison(item.id, true))),
      ]));
    }

    form.addEventListener('submit', event => { event.preventDefault(); run(refresh); });
    form.addEventListener('reset', () => setTimeout(() => run(refresh), 0));
    root.querySelector('[data-stats]').addEventListener('click', () => run(async () => {
      const {data} = await request('stats');
      report(data, node('p', '共 ' + data.contentCount + ' 篇内容、' + data.totalCount + ' 个版本'),
        table({action: '操作', count: '版本数', lastTimeText: '最近记录'}, data.actionStats),
        table({status: '内容状态', count: '版本数', lastTimeText: '最近记录'}, data.statusStats));
    }));
    run(refresh);
  }

  for (const root of document.querySelectorAll('[data-revision-workbench]:not([data-mounted])')) {
    root.dataset.mounted = '1';
    mount(root);
  }
})();
