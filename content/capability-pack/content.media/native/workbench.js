(() => {
  function text(tag, value) {
    const element = document.createElement(tag);
    element.textContent = value ?? '';
    return element;
  }

  function button(label, action) {
    const element = text('button', label);
    element.type = 'button';
    element.addEventListener('click', action);
    return element;
  }

  function table(columns, rows, controls) {
    const element = document.createElement('table');
    element.className = 'layui-table';
    const header = element.createTHead().insertRow();
    if (controls) header.append(text('th', '选中'));
    for (const label of Object.values(columns)) header.append(text('th', label));
    if (controls) header.append(text('th', '操作'));
    const tbody = element.createTBody();
    for (const row of rows) {
      const tr = tbody.insertRow(), actions = controls ? controls(row) : null;
      if (actions) tr.insertCell().append(actions[0]);
      for (const key of Object.keys(columns)) tr.append(text('td', row[key]));
      if (actions) tr.insertCell().append(...actions.slice(1));
    }
    return element;
  }

  function mount(root) {
    const api = '/admin/api/plugin/' + encodeURIComponent(root.dataset.xid) + '/media/';
    const input = name => root.querySelector('[data-' + name + ']');
    const form = input('asset'), filter = input('filter'), refs = input('refs');
    const status = root.querySelector('[role=status]'), results = input('results');
    const fields = ['id', 'title', 'attachmentXid', 'url', 'mime', 'ext', 'size', 'width', 'height'];
    let busy = false, popup = null;

    async function request(path, body) {
      const response = await fetch(path[0] === '/' ? path : api + path, body === undefined ? {} :
        {method: 'POST', headers: {'Content-Type': 'application/json'}, body: JSON.stringify(body)});
      if (!response.ok) throw new Error('请求失败（' + response.status + '）');
      const value = await response.json();
      if (!value.result) throw new Error(value.message || '操作失败');
      return value;
    }

    async function run(action) {
      if (busy) return;
      busy = true;
      status.textContent = '';
      try { await action(); }
      catch (error) { status.textContent = error.message; }
      finally { busy = false; }
    }

    function fill(asset) {
      form.reset();
      for (const key of fields)
        if (asset[key] !== undefined) form.elements[key].value = asset[key];
      form.elements.enabled.checked = asset.status !== 0;
    }

    function attachment(asset) {
      const id = asset.xid || form.elements.attachmentXid.value;
      form.elements.attachmentXid.value = id;
      if (!form.elements.title.value) form.elements.title.value = asset.filename || id;
      form.elements.url.value = asset.url || '/attachment?xid=' + encodeURIComponent(id);
      for (const key of ['mime', 'ext', 'size']) form.elements[key].value = asset[key] ?? '';
    }

    async function refList() {
      const {data} = await request('ref/list?' + new URLSearchParams(new FormData(refs)));
      results.replaceChildren(table({mediaId: '媒体 ID', mediaTitle: '媒体', contentId: '内容 ID', contentTitle: '内容',
        refType: '引用类型', createTimeText: '引用时间'}, data));
    }

    function actions(row) {
      const selected = document.createElement('input');
      selected.type = 'checkbox';
      selected.value = row.id;
      selected.setAttribute('aria-label', '选择媒体 ' + row.id);
      return [selected, button('编辑', () => fill(row)), button('引用', () => run(async () => {
        refs.elements.mediaId.value = row.id;
        await refList();
      })), button('删除', () => {
        if (window.confirm('删除媒体 ' + row.id + '？')) run(async () => {
          await request('delete', {id: row.id});
          if (Number(form.elements.id.value) === row.id) form.reset();
          await load();
        });
      })];
    }

    async function load() {
      const {data} = await request('list?' + new URLSearchParams(new FormData(filter)));
      input('assets').replaceChildren(table({id: 'ID', attachmentXid: '附件 XID', title: '标题', url: 'URL', mime: 'MIME', size: '字节',
        width: '宽度', height: '高度', refCount: '引用数', status: '状态', updateTimeText: '更新时间'}, data, actions));
    }

    form.addEventListener('submit', event => {
      event.preventDefault();
      run(async () => {
        const data = Object.fromEntries(new FormData(form));
        for (const key of ['id', 'size', 'width', 'height']) data[key] = Number(data[key] || 0);
        data.status = form.elements.enabled.checked ? 1 : 0;
        delete data.enabled;
        await request('save', data);
        form.reset();
        await load();
        status.textContent = '媒体已保存';
      });
    });
    filter.addEventListener('submit', event => { event.preventDefault(); run(load); });
    filter.addEventListener('reset', () => setTimeout(() => run(load), 0));
    refs.addEventListener('submit', event => { event.preventDefault(); run(refList); });
    input('fill').addEventListener('click', () => run(async () => {
      const id = form.elements.attachmentXid.value.trim();
      if (!id) throw new Error('请填写附件 XID');
      const {data} = await request('/admin/attachment/get?xid=' + encodeURIComponent(id));
      attachment(data);
    }));
    input('upload').addEventListener('click', () => { popup = window.open('/admin/view/attachment/upload?picker=media', '_blank'); });
    window.addEventListener('message', event => {
      if (root.isConnected && popup && event.source === popup && event.origin === location.origin &&
          event.data?.type === 'xadminAttachmentUploaded') attachment(event.data.data || event.data);
    });
    input('detect').addEventListener('click', () => run(async () => {
      const url = new URL(form.elements.url.value, location.origin);
      if (!form.elements.url.value || !['http:', 'https:'].includes(url.protocol)) throw new Error('请输入图片 URL');
      const image = new Image();
      image.src = url.href;
      await image.decode();
      form.elements.width.value = image.naturalWidth;
      form.elements.height.value = image.naturalHeight;
    }));
    input('batch').addEventListener('click', () => run(async () => {
      const ids = [...input('assets').querySelectorAll('input:checked')].map(item => Number(item.value));
      if (!ids.length) throw new Error('请选择媒体资源');
      const action = input('batch-action').value;
      if (action === 'delete' && !window.confirm('删除所选媒体？')) return;
      const report = await request('batch', {ids, action});
      const raw = text('details');
      raw.append(text('summary', '查看 JSON'), text('pre', JSON.stringify(report, null, 2)));
      results.replaceChildren(text('p', '处理 ' + report.totalCount + ' 条，成功 ' + report.successCount + ' 条'),
        table({id: 'ID', message: '结果'}, report.data), raw);
      await load();
    }));
    input('health').onclick = () => run(async () => {
      const v = await request('health');
      results.replaceChildren(text('p', '媒体 ' + v.total + '，重复来源 ' + v.duplicateSources + '，失效媒体引用 ' + v.brokenMediaRefs),
        text('p', '未被有效内容引用 ' + v.unreferenced + ' 个，共 ' + v.unreferencedBytes + ' 字节。仅列最近 50 个，请核对外部使用情况。'),
        table({id:'ID', title:'名称', size:'字节'}, v.data));
    });
    run(load);
  }

  for (const root of document.querySelectorAll('[data-media-workbench]:not([data-mounted])')) {
    root.dataset.mounted = '1';
    mount(root);
  }
})();
