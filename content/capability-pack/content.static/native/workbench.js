(function () {
  'use strict';
  const page = document.querySelector('[data-static-workbench]:not([data-bound])');
  if (!page) return;
  page.dataset.bound = 'true';
  const find = (name) => page.querySelector('[data-static-' + name + ']');
  const base = '/admin/api/plugin/' + encodeURIComponent(page.dataset.plugin) + '/static/';
  const rule = find('rule');
  let sequence = 0;

  async function api(path, body) {
    const response = await fetch(base + path, body ? {
      method: 'POST', headers: {'Content-Type': 'application/json'}, body: JSON.stringify(body)
    } : undefined);
    if (!response.ok) throw new Error(response.status === 403 ? '权限不足' : '请求失败');
    const result = await response.json();
    if (!result.result) throw new Error(result.message || '请求失败');
    return result;
  }

  function action(label, apply) {
    const button = document.createElement('button');
    button.type = 'button';
    button.className = 'layui-btn layui-btn-primary layui-btn-xs';
    button.textContent = label;
    button.addEventListener('click', apply);
    return button;
  }

  function table(element, columns, items, actions) {
    const output = document.createElement('table');
    output.className = 'layui-table';
    const header = output.createTHead().insertRow();
    for (const [, label] of columns) {
      const cell = document.createElement('th');
      cell.textContent = label;
      header.appendChild(cell);
    }
    if (actions) {
      const cell = document.createElement('th');
      cell.textContent = '操作';
      header.appendChild(cell);
    }
    const body = output.createTBody();
    for (const item of items) {
      const row = body.insertRow();
      for (const [key] of columns) row.insertCell().textContent = String(item[key] ?? '');
      if (actions) row.insertCell().append(...actions(item));
    }
    element.replaceChildren(output);
  }

  function formData(form) {
    const values = Object.fromEntries(new FormData(form));
    for (const key of ['id', 'targetId', 'ruleId', 'status']) {
      if (key in values) values[key] = Number(values[key]);
    }
    return values;
  }

  async function refresh() {
    const current = ++sequence;
    const [stats, rules, jobs, artifacts] = await Promise.all(
      ['stats', 'rule/list', 'task/list', 'artifact/list'].map((path) => api(path))
    );
    if (current !== sequence) return;
    table(find('summary'), [['enabledRuleCount', '启用规则'], ['successTaskCount', '生成成功'],
      ['failedTaskCount', '生成失败'], ['artifactCount', '产物']], [stats.data]);
    table(find('rules'), [['id', 'ID'], ['name', '名称'], ['pathPattern', '路径'], ['templateName', '模板'],
      ['status', '状态'], ['warning', '警告']], rules.data, (row) => [
      action('编辑', () => {
        for (const key of ['id', 'name', 'pathPattern', 'templateName', 'status']) rule.elements[key].value = row[key] ?? '';
        rule.elements.name.focus();
      }),
      action('删除', () => {
        if (window.confirm('删除这条输出规则？')) run(() => api('rule/delete', {id: row.id}), true);
      })
    ]);
    table(find('jobs'), [['id', 'ID'], ['ruleId', '规则'], ['targetId', '内容'], ['status', '状态'],
      ['message', '结果'], ['finishTimeText', '完成时间']], jobs.data, (row) => [
      action('详情', () => run(() => api('task/status?id=' + row.id))),
      action('重试', () => run(() => api('task/retry', {id: row.id}), true))
    ]);
    table(find('artifacts'), [['id', 'ID'], ['ruleId', '规则'], ['targetId', '内容'], ['path', 'URL'],
      ['updateTimeText', '更新时间']], artifacts.data);
  }

  async function run(work, reload) {
    try {
      const result = await work();
      if (result) {
        find('status').textContent = result.message || '已完成';
        find('diagnostics').textContent = JSON.stringify(result, null, 2);
      }
      if (reload) await refresh();
    } catch (error) { find('status').textContent = error.message; }
  }

  find('refresh').addEventListener('click', () => run(refresh));
  rule.addEventListener('submit', (event) => { event.preventDefault(); run(() => api('rule/save', formData(rule)), true); });
  find('preview-rule').addEventListener('click', () => run(() => api('rule/preview', {
    ...formData(rule), targetId: Number(find('operation').elements.targetId.value)
  })));
  find('operation').addEventListener('submit', (event) => {
    event.preventDefault();
    const path = event.submitter?.value || 'generate';
    const values = formData(event.currentTarget);
    if (path === 'clean' && !window.confirm('清理匹配的静态产物？')) return;
    run(() => api(path, values), true);
  });
  run(refresh);
}());
