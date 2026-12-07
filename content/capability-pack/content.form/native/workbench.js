(() => {
  const panels = {
    definitions: {path: 'list', columns: {id: 'ID', formKey: 'Key', title: '标题', contentId: '内容 ID', status: '状态', updateTimeText: '更新时间'}},
    submissions: {path: 'submission/list', columns: {id: 'ID', formTitle: '表单', contentId: '内容 ID', dataJson: '提交数据', ip: 'IP',
      status: '状态', processNote: '处理备注', processedBy: '处理人', createTimeText: '提交时间'}},
    notifications: {path: 'notification/list', columns: {id: 'ID', submissionId: '提交 ID', event: '事件', title: '标题',
      body: '通知内容', status: '状态', createTimeText: '通知时间', readTimeText: '已读时间'}}
  };

  function cell(tag, text) {
    const node = document.createElement(tag);
    node.textContent = text ?? '';
    return node;
  }

  function button(text, action) {
    const node = cell('button', text);
    node.type = 'button';
    node.addEventListener('click', action);
    return node;
  }

  function renderTable(table, columns, rows, actions) {
    const head = table.tHead.insertRow();
    for (const label of Object.values(columns)) head.append(cell('th', label));
    if (actions) head.append(cell('th', '操作'));
    for (const row of rows) {
      const tr = table.tBodies[0].insertRow();
      for (const key of Object.keys(columns)) tr.append(cell('td', row[key]));
      if (actions) tr.insertCell().append(...actions(row));
    }
  }

  function reportTable(columns, rows) {
    const table = document.createElement('table');
    table.className = 'layui-table';
    table.createTHead();
    table.createTBody();
    renderTable(table, columns, rows);
    return table;
  }

  function mount(root) {
    const api = '/admin/api/plugin/' + encodeURIComponent(root.dataset.xid) + '/form/';
    const result = root.querySelector('[role=status]');
    const definition = root.querySelector('[data-definition]');
    const schemaText = definition.elements.schemaJson;
    const designer = root.querySelector('[data-designer]');
    const preview = root.querySelector('[data-preview]');
    let active = 'definitions', selected = -1, busy = false;

    async function request(path, body) {
      const response = await fetch(api + path, body === undefined ? {} :
        {method: 'POST', headers: {'Content-Type': 'application/json'}, body: JSON.stringify(body)});
      const data = await response.json();
      if (!response.ok || !data.result) throw new Error(data.message || '操作失败');
      return data;
    }

    async function run(action) {
      if (busy) return;
      busy = true;
      result.textContent = '';
      try { await action(); }
      catch (error) { result.textContent = error.message; }
      finally { busy = false; }
    }

    const panel = name => root.querySelector(`[data-panel="${name}"]`);
    const readSchema = () => {
      const schema = JSON.parse(schemaText.value || '{}');
      if (!schema || typeof schema !== 'object' || Array.isArray(schema)) throw new Error('表单结构必须是对象');
      if (schema.fields !== undefined && !Array.isArray(schema.fields)) throw new Error('fields 必须是数组');
      return schema;
    };

    function pickField(index, field = {}) {
      selected = index;
      designer.reset();
      for (const key of ['name', 'label', 'type', 'placeholder', 'min', 'max', 'pattern'])
        if (field[key] !== undefined) designer.elements[key].value = field[key];
      const options = field.options || field.list;
      if (Array.isArray(options)) designer.elements.options.value = options.map(option =>
        option && typeof option === 'object' ? (option.value ?? option.key ?? '') : option).join(', ');
      designer.elements.required.checked = !!field.required;
    }

    function writeSchema(schema) {
      schemaText.value = JSON.stringify(schema, null, 2);
      showSchema();
    }

    function moveField(index, offset) {
      const schema = readSchema(), fields = schema.fields || [];
      const next = index + offset;
      if (offset === 0) {
        const [removed] = fields.splice(index, 1);
        if (Array.isArray(schema.required)) schema.required = schema.required.filter(name => name !== removed?.name);
      } else if (next >= 0 && next < fields.length) {
        [fields[index], fields[next]] = [fields[next], fields[index]];
      }
      pickField(-1);
      writeSchema(schema);
    }

    function showSchema() {
      preview.replaceChildren();
      try {
        const fields = readSchema().fields || [];
        const names = new Set();
        fields.forEach((field, index) => {
          const name = field?.name;
          const invalid = typeof name !== 'string' || !name.trim() || names.has(name);
          names.add(name);
          const row = cell('li', invalid ? '缺少字段名或名称重复 ' : `${field.label || name}（${field.type || 'text'}） `);
          row.append(button('编辑', () => pickField(index, field || {})),
            button('上移', () => moveField(index, -1)), button('下移', () => moveField(index, 1)),
            button('删除', () => moveField(index, 0)));
          preview.append(row);
        });
      } catch (error) { preview.append(cell('li', error.message)); }
    }

    function checkSchema(schema) {
      const names = new Set();
      for (const field of schema.fields || []) {
        if (typeof field?.name !== 'string' || !field.name.trim() || names.has(field.name))
          throw new Error('字段名必须非空且唯一');
        names.add(field.name);
      }
      if (schema.required !== undefined && (!Array.isArray(schema.required) || schema.required.some(name => !names.has(name)) ||
          new Set(schema.required).size !== schema.required.length)) throw new Error('required 必须包含存在且唯一的字段名');
      return schema;
    }

    function fillDefinition(row = {}) {
      definition.reset();
      for (const key of ['id', 'formKey', 'title', 'contentId', 'status', 'schemaJson'])
        if (row[key] !== undefined) definition.elements[key].value = row[key];
      pickField(-1);
      showSchema();
    }

    async function load(name) {
      const element = panel(name), table = element.querySelector('[data-table]'), filter = element.querySelector('[data-filter]');
      const query = new URLSearchParams();
      if (filter) for (const [key, value] of new FormData(filter)) if (value !== '') query.set(key, value);
      const settings = panels[name], response = await request(settings.path + '?' + query);
      table.tHead.replaceChildren();
      table.tBodies[0].replaceChildren();
      renderTable(table, settings.columns, response.data, actions[name]);
    }

    const actions = {
      definitions: row => [button('编辑', () => fillDefinition(row)), button('删除', () => {
        if (window.confirm('删除此表单定义？')) run(async () => {
          await request('delete', {id: row.id});
          if (Number(definition.elements.id.value) === row.id) fillDefinition();
          await load('definitions');
        });
      })],
      submissions: row => [button('处理', () => {
        const processNote = window.prompt('处理备注', row.processNote || '');
        if (processNote !== null) run(async () => {
          await request('submission/status', {id: row.id, status: 2, processNote});
          await load('submissions');
        });
      })],
      notifications: row => [button(row.status ? '标为未读' : '标为已读', () => run(async () => {
        await request('notification/status', {id: row.id, status: row.status ? 0 : 1});
        await load('notifications');
      })), button('重放', () => run(async () => {
        const replay = await request('notification/replay', {id: row.id});
        result.textContent = `已创建通知 ${replay.newNotificationId}，任务 ${replay.backgroundTaskId}`;
        await load('notifications');
      }))]
    };

    function report(name, data) {
      const area = panel(name).querySelector('[data-report]');
      area.replaceChildren();
      const groups = name === 'submissions' ? [
        ['状态统计', {status: '状态', count: '条数', lastCreateTimeText: '最近提交'}, data.statusStats],
        ['表单统计', {formTitle: '表单', count: '条数', processedCount: '已处理', lastCreateTimeText: '最近提交'}, data.formStats]
      ] : [['事件统计', {event: '事件', count: '条数', unreadCount: '未读', lastCreateTimeText: '最近通知'}, data.events]];
      area.append(cell('p', name === 'submissions' ?
        `共 ${data.totalCount} 条，${data.unprocessedCount} 条待处理` : `共 ${data.totalCount} 条，${data.unreadCount} 条未读`));
      for (const [title, columns, rows] of groups) area.append(cell('h3', title), reportTable(columns, rows));
      const details = document.createElement('details');
      details.append(cell('summary', '统计 JSON'), cell('pre', JSON.stringify(data, null, 2)));
      area.append(details);
    }

    definition.addEventListener('submit', event => {
      event.preventDefault();
      run(async () => {
        checkSchema(readSchema());
        const values = Object.fromEntries(new FormData(definition));
        for (const key of ['id', 'status', 'contentId']) values[key] = Number(values[key] || 0);
        await request('save', values);
        fillDefinition();
        await load('definitions');
        result.textContent = '表单已保存';
      });
    });
    designer.addEventListener('submit', event => {
      event.preventDefault();
      run(() => {
        const schema = readSchema(), fields = schema.fields ||= [];
        const values = Object.fromEntries(new FormData(designer));
        const old = selected >= 0 ? fields[selected] : null;
        const field = {...old, name: values.name, type: values.type, required: designer.elements.required.checked};
        for (const key of ['label', 'placeholder', 'pattern', 'min', 'max']) {
          if (values[key]) field[key] = key === 'min' || key === 'max' ? Number(values[key]) : values[key];
          else delete field[key];
        }
        if (values.options) {
          const options = values.options.split(',').map(value => value.trim()).filter(Boolean);
          const previous = old?.list || old?.options;
          if (Array.isArray(previous) && previous.every(option => option && typeof option === 'object'))
            field.options = options.map(value => previous.find(option => String(option.value ?? option.key) === value) || value);
          else field.options = options;
          delete field.list;
        } else { delete field.options; delete field.list; }
        if (selected >= 0) {
          fields[selected] = field;
          if (Array.isArray(schema.required)) schema.required = schema.required.map(name => name === old?.name ? field.name : name);
        } else fields.push(field);
        writeSchema(checkSchema(schema));
        pickField(-1);
      });
    });
    schemaText.addEventListener('input', () => { pickField(-1); showSchema(); });
    root.querySelector('[data-new]').addEventListener('click', () => fillDefinition());
    root.querySelector('[data-add-field]').addEventListener('click', () => pickField(-1));
    root.querySelector('[data-format]').addEventListener('click', () => run(() => {
      writeSchema(checkSchema(readSchema()));
      result.textContent = '表单结构已检查';
    }));
    for (const selector of root.querySelectorAll('[data-open]')) selector.addEventListener('click', () => run(async () => {
      active = selector.dataset.open;
      for (const name of Object.keys(panels)) panel(name).hidden = name !== active;
      await load(active);
    }));
    for (const name of ['submissions', 'notifications']) {
      const element = panel(name), type = name === 'submissions' ? 'submission' : 'notification';
      element.querySelector('[data-filter]').addEventListener('submit', event => {
        event.preventDefault();
        run(() => load(name));
      });
      element.querySelector('[data-filter]').addEventListener('reset', () => setTimeout(() => run(() => load(name)), 0));
      element.querySelector('[data-stats]').addEventListener('click', () => run(async () => report(name, (await request(type + '/stats')).data)));
    }
    root.querySelector('[data-export]').addEventListener('click', () => run(async () => {
      const response = await request('submission/export');
      const area = panel('submissions').querySelector('[data-report]');
      const raw = document.createElement('details');
      raw.append(cell('summary', '导出 JSON'));
      raw.addEventListener('toggle', () => { if (raw.open) raw.append(cell('pre', response.json)); }, {once: true});
      const preview = reportTable({id: 'ID', formId: '表单 ID', formKey: '表单 Key', contentId: '内容 ID', status: '状态',
        createTimeText: '提交时间'}, response.data.slice(0, 10));
      const download = button('下载 JSON', () => {
        const url = URL.createObjectURL(new Blob([response.json], {type: 'application/json'}));
        const link = document.createElement('a');
        link.href = url;
        link.download = 'form-submissions.json';
        link.click();
        setTimeout(() => URL.revokeObjectURL(url), 1000);
      });
      area.replaceChildren(cell('p', `已导出 ${response.count} 条（上限 ${response.limit}），预览前 10 条`), preview, download, raw);
    }));
    run(() => load(active));
  }

  for (const root of document.querySelectorAll('[data-form-workbench]:not([data-mounted])')) {
    root.dataset.mounted = '1';
    mount(root);
  }
})();
