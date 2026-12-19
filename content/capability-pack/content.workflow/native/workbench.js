(function () {
  'use strict';
  const page = document.querySelector('[data-workflow-workbench]:not([data-bound])');
  if (!page) return;
  page.dataset.bound = 'true';
  const $ = (name) => page.querySelector('[data-workflow-' + name + ']');
  const base = '/admin/api/plugin/' + encodeURIComponent(page.dataset.plugin) + '/workflow/';
  const diagnostics = {};
  let requestNumber = 0;

  async function api(path, data) {
    const response = await fetch(base + path, data ? {method: 'POST',
      headers: {'Content-Type': 'application/json'}, body: JSON.stringify(data)} : undefined);
    if (!response.ok) throw new Error(response.status === 403 ? '权限不足' : '请求失败');
    const json = await response.json();
    if (!json.result) throw new Error(json.message || '请求失败');
    return json;
  }

  function table(target, fields, rows) {
    const result = document.createElement('table');
    result.className = 'layui-table';
    const header = result.createTHead().insertRow();
    fields.forEach(([, label]) => {
      const cell = document.createElement('th');
      cell.textContent = label;
      header.appendChild(cell);
    });
    const body = result.createTBody();
    rows.forEach((row) => {
      const line = body.insertRow();
      fields.forEach(([name]) => { line.insertCell().textContent = String(row[name] ?? ''); });
    });
    target.appendChild(result);
  }

  function filter(form) {
    const params = new URLSearchParams();
    for (const [name, value] of new FormData(form)) if (value) params.set(name, value);
    return '?' + params;
  }

  async function refresh() {
    const number = ++requestNumber;
    const query = filter($('filter'));
    const [stats, todo, log, notifications] = await Promise.all([
      api('stats'), api('todo/list' + query), api('log/list' + query), api('notification/list' + query)
    ]);
    if (number !== requestNumber) return;
    const data = stats.data;
    $('summary').replaceChildren();
    table($('summary'), [['todoCount', '待办'], ['logCount', '流转次数'], ['unreadNotificationCount', '未读通知'],
      ['dueCount', '到期数'], ['blockedTimestampCount', '时间格式不明（需重新排期）'],
      ['requiredApprovals', '所需通过次数'], ['requireDistinctApprovers', '要求不同审核人']],
    [Object.assign({}, data, data.scheduledDue, data.approvalConfig)]);
    const plan = data.workflowPlan;
    for (const option of $('action').elements.action.options) {
      option.disabled = !plan.transitions.some(t => t.action === option.value);
    }
    $('plan').replaceChildren();
    if (plan.reviewStages?.length) {
      table($('plan'), [['stage', '审核顺序'], ['reviewer', '管理员 ID']],
        plan.reviewStages.map((reviewer, i) => ({stage: i + 1, reviewer})));
    }
    table($('plan'), [['key', '状态'], ['owner', '处理角色'], ['status', '状态值']], plan.nodes);
    table($('plan'), [['action', '动作'], ['fromNode', '起点'], ['toNode', '结果'], ['permission', '权限']], plan.transitions);
    table($('plan'), [['action', '动作'], ['count', '流转次数'], ['lastTimeText', '最后执行']], data.actionStats);
    table($('plan'), [['action', '动作'], ['count', '通知数'], ['lastTimeText', '最近通知']], data.notificationActionStats);
    ['todo', 'log', 'notifications'].forEach((name) => $(name).replaceChildren());
    table($('todo'), [['id', '内容 ID'], ['title', '标题'], ['status', '状态'],
      ['assigneeId', '指派对象'], ['lastReason', '原因']], todo.data);
    table($('log'), [['contentId', '内容 ID'], ['action', '动作'], ['fromStatus', '原状态'],
      ['toStatus', '新状态'], ['operatorId', '操作人'], ['createTimeText', '时间']], log.data);
    table($('notifications'), [['contentId', '内容 ID'], ['action', '动作'], ['message', '通知'],
      ['assigneeId', '指派对象'], ['readStatus', '已读']], notifications.data);
    diagnostics.stats = data;
    $('diagnostics').textContent = JSON.stringify(diagnostics, null, 2);
  }

  function run(work) {
    $('status').textContent = '';
    work().catch((error) => { $('status').textContent = error.message; });
  }

  $('refresh').addEventListener('click', () => run(refresh));
  $('filter').addEventListener('submit', (event) => { event.preventDefault(); run(refresh); });
  $('action').addEventListener('submit', (event) => {
    event.preventDefault();
    const data = Object.fromEntries(new FormData(event.currentTarget));
    run(async () => {
      data.id = Number(data.id);
      data.assigneeId = Number(data.assigneeId);
      if (data.action === 'schedule' && !data.publishAt) throw new Error('请选择发布时间');
      if (data.publishAt) data.publishAt = new Date(data.publishAt).getTime() + 62135596800000;
      const reply = await api('action', data);
      diagnostics.action = reply;
      $('action-result').replaceChildren();
      table($('action-result'), [['id', '内容 ID'], ['status', '状态'], ['approvalCount', '已通过次数'],
        ['approvalPending', '待继续审核'], ['notificationSaved', '通知入库'], ['publishAtText', '发布时间']], [reply]);
      $('status').textContent = '流程已更新';
      await refresh();
    });
  });
  $('run').addEventListener('submit', (event) => {
    event.preventDefault();
    const limit = Number(new FormData(event.currentTarget).get('limit'));
    run(async () => {
      const reply = await api('scheduled-publish', {limit});
      diagnostics.scheduled = reply;
      $('status').textContent = '本次发布 ' + reply.published + ' 条，处理上限 ' + reply.limit + ' 条';
      await refresh();
    });
  });
  run(refresh);
}());
