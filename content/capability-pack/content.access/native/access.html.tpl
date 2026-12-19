<section id="{{PLUGIN_DOM_ID_BASE}}">
  <h2>阅读权限</h2>
  <form data-form class="layui-form">
    <input name="id" type="hidden" value="0">
    <label>目标类型 <select name="targetType" lay-ignore><option value="content">内容</option><option value="category">栏目</option></select></label>
    <label>目标 ID <input name="targetId" type="number" min="1" required></label>
    <label>阅读方式 <select name="accessMode" lay-ignore>
      <option value="public">公开</option><option value="login">登录</option><option value="level">等级</option>
      <option value="group">会员组</option><option value="password">密码</option><option value="paid">付费</option>
      <option value="private">私有</option>
    </select></label>
    <label>阅读等级 <input name="requiredReadLevel" type="number" min="0" value="0"></label>
    <label>会员组 ID <input name="memberGroupIds" placeholder="以逗号分隔"></label>
    <label>阅读密码 <input name="password" type="password" autocomplete="new-password"></label>
    <label>价格（分） <input name="price" type="number" min="0" value="0"></label>
    <label>状态 <select name="status" lay-ignore><option value="1">启用</option><option value="0">停用</option></select></label>
    <button class="layui-btn" type="submit">保存规则</button>
    <button class="layui-btn layui-btn-primary" type="reset">新建规则</button>
  </form>
  <p data-message role="status"></p>
  <p data-totals></p>
  <table class="layui-table"><thead><tr><th>阅读方式</th><th>总计</th><th>启用</th><th>停用</th></tr></thead><tbody data-modes></tbody></table>
  <table class="layui-table"><thead><tr><th>目标</th><th>方式</th><th>状态</th><th>更新时间</th><th>操作</th></tr></thead><tbody data-rules></tbody></table>
</section>
<script>
(() => {
  const root = document.getElementById('{{PLUGIN_DOM_ID_BASE}}');
  const api = '/admin/api/plugin/{{PLUGIN_XID}}/access/rule';
  const form = root.querySelector('[data-form]');
  const message = root.querySelector('[data-message]');
  const modeLabels = Object.fromEntries(Array.from(form.elements.accessMode.options, item => [item.value, item.textContent]));
  async function request(path, body) {
    const response = await fetch(api + path, body ? {
      method: 'POST', headers: {'Content-Type': 'application/json'}, body: JSON.stringify(body)
    } : {});
    const result = await response.json();
    if (!response.ok || !result.result) throw new Error(result.message || '操作失败');
    return result.data;
  }
  function row(table, fields) {
    const entry = table.insertRow();
    for (const value of fields) entry.insertCell().textContent = value;
    return entry;
  }
  function button(label, click) {
    const item = document.createElement('button');
    item.type = 'button';
    item.className = 'layui-btn layui-btn-xs';
    item.textContent = label;
    item.addEventListener('click', click);
    return item;
  }
  async function refresh() {
    const [rules, stats] = await Promise.all([request('/list'), request('/stats')]);
    root.querySelector('[data-totals]').textContent = `内容规则 ${stats.contentRuleCount}，栏目规则 ${stats.categoryRuleCount}`;
    const modes = root.querySelector('[data-modes]');
    const table = root.querySelector('[data-rules]');
    modes.replaceChildren();
    table.replaceChildren();
    for (const mode of stats.modeStats) row(modes, [modeLabels[mode.accessMode], mode.totalCount, mode.enabledCount, mode.disabledCount]);
    for (const rule of rules) {
      const target = `${rule.targetType === 'category' ? '栏目' : '内容'} ${rule.targetId} ${rule.contentTitle}`;
      const actions = row(table, [target, modeLabels[rule.accessMode], rule.status ? '启用' : '停用', rule.updateTimeText]).insertCell();
      if (rule.accessMode === 'paid' && rule.targetType === 'content' && rule.status) {
        const link = document.createElement('a');
        link.href = '/api/plugin/{{PLUGIN_XID}}/access/checkout?contentId=' + rule.targetId;
        link.textContent = '购买页 ';
        link.target = '_blank';
        link.rel = 'noopener';
        actions.append(link);
      }
      actions.append(button('编辑', () => {
        form.reset();
        for (const field of form.elements) {
          if (field.name && Object.hasOwn(rule, field.name)) field.value = rule[field.name];
        }
        form.elements.targetId.focus();
      }), button('删除', async () => {
        if (!window.confirm('删除这条阅读规则？')) return;
        try { await request('/delete', {id: rule.id}); form.reset(); await refresh(); }
        catch (error) { message.textContent = error.message; }
      }));
    }
  }
  form.addEventListener('submit', async event => {
    event.preventDefault();
    const body = Object.fromEntries(new FormData(form));
    for (const key of ['id', 'targetId', 'requiredReadLevel', 'price', 'status']) body[key] = Number(body[key]);
    try { await request('/save', body); form.reset(); await refresh(); message.textContent = '已保存'; }
    catch (error) { message.textContent = error.message; }
  });
  refresh().catch(error => { message.textContent = error.message; });
})();
</script>
