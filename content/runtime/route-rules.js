(() => {
  const routeRulePanel = `
    <h3>URL 规则</h3>
    <p data-rule-summary></p>
    <p role="status" data-rule-status></p>
    <form data-rule-filter>
      <label>来源包 <input name="sourcePack"></label>
      <label>关键字 <input name="keyword"></label>
      <label>状态 <select name="status"><option value="">全部</option><option value="1">启用</option><option value="0">停用</option></select></label>
      <label><input type="checkbox" name="warningOnly" value="1">仅有提示</label>
      <button>筛选</button>
      <button type="button" data-rule-validate>校验规则</button>
      <button type="button" data-rule-refresh>同步并重载</button>
    </form>
    <ul data-rule-warnings></ul>
    <form data-rule-edit>
      <input type="hidden" name="id">
      <label>规则来源 <select name="ruleType" required></select></label>
      <label>规则键 <input name="ruleKey" maxlength="512" required></label>
      <label>匹配模式 <input name="matchPattern" maxlength="1024" placeholder="/archive/{slug}" required></label>
      <label>目标路径 <input name="targetPath" maxlength="1024"></label>
      <label>优先级 <input name="priority" type="number" value="0" min="-2147483648" max="2147483647" required></label>
      <label>状态 <select name="status"><option value="1">启用</option><option value="0">停用</option></select></label>
      <button>保存规则</button><button type="reset">新建规则</button>
    </form>
    <div style="overflow:auto">
      <table class="layui-table">
        <thead><tr><th>来源包</th><th>规则键</th><th>匹配模式</th><th>目标路径</th><th>优先级</th><th>状态</th><th>诊断</th><th>操作</th></tr></thead>
        <tbody data-rule-rows></tbody>
      </table>
    </div>
  `;
  const actions = ['edit', 'toggle', 'up', 'down'];

  async function mount(root) {
    root.innerHTML = routeRulePanel;
    const api = `/admin/api/plugin/${encodeURIComponent(root.dataset.xid)}/route-rule/`;
    const edit = root.querySelector('[data-rule-edit]');
    const filters = root.querySelector('[data-rule-filter]');
    const rows = root.querySelector('[data-rule-rows]');
    const status = root.querySelector('[data-rule-status]');
    const summary = root.querySelector('[data-rule-summary]');
    const warnings = root.querySelector('[data-rule-warnings]');
    const providers = new Map();
    let records = [];
    let busy = false;

    async function request(path, body) {
      const response = await fetch(api + path, body === undefined ? {} : {
        method: 'POST', headers: {'Content-Type': 'application/json'}, body: JSON.stringify(body)
      });
      const payload = await response.json();
      if (!response.ok || !payload.result) {
        throw new Error(payload.compileMessage || payload.routeRefreshError || payload.message || '操作失败');
      }
      return payload;
    }

    function report(error) {
      status.textContent = error.message;
    }

    function button(action, label) {
      const element = document.createElement('button');
      element.type = 'button';
      element.dataset.action = action;
      element.textContent = label;
      return element;
    }

    function render() {
      rows.replaceChildren();
      records.forEach((record, index) => {
        const row = rows.insertRow();
        row.dataset.index = index;
        for (const value of [record.sourcePack || record.packId, record.ruleKey, record.matchPattern || record.pattern,
          record.targetPath, record.priority, record.status ? '启用' : '停用', record.compileMessage || record.warning]) {
          row.insertCell().textContent = value ?? '';
        }
        const cell = row.insertCell();
        if (record.managedFlag) {
          if (providers.has(record.ruleType)) cell.append(button('edit', '编辑'));
          cell.append(button('toggle', record.status ? '停用' : '启用'), button('up', '上移'), button('down', '下移'));
        }
      });
    }

    async function reload() {
      const query = new URLSearchParams(new FormData(filters));
      const [list, stats, plan] = await Promise.all([request('list?' + query), request('stats'), request('plan')]);
      records = list.data;
      const lastType = edit.elements.ruleType.value;
      providers.clear();
      edit.elements.ruleType.replaceChildren();
      for (const type of ['slug', 'redirect', 'static']) {
        if (!plan.data.packsMounted[type]) continue;
        const info = type === 'static' ? plan.data.staticRule : plan.data[type];
        providers.set(type, info.packId || 'content.' + type);
        edit.elements.ruleType.add(new Option(info.packId || 'content.' + type, type));
      }
      if (providers.has(lastType)) edit.elements.ruleType.value = lastType;
      summary.textContent = `共 ${stats.data.totalCount} 条规则，${plan.data.runtimeRouteCount} 条人工规则已发布，${stats.data.warningCount} 条有提示`;
      render();
    }

    async function run(operation) {
      if (busy) return;
      busy = true;
      status.textContent = '';
      try {
        await operation();
      } catch (error) {
        report(error);
      } finally {
        busy = false;
      }
    }

    filters.addEventListener('submit', event => {
      event.preventDefault();
      run(reload);
    });

    edit.addEventListener('submit', event => {
      event.preventDefault();
      run(async () => {
        const values = Object.fromEntries(new FormData(edit));
        values.id = Number(values.id);
        values.priority = Number(values.priority);
        values.status = Number(values.status);
        values.sourcePack = providers.get(values.ruleType);
        const saved = await request('save', values);
        edit.reset();
        edit.elements.id.value = '';
        await reload();
        status.textContent = `已保存规则 #${saved.id}`;
      });
    });

    rows.addEventListener('click', event => {
      const control = event.target.closest('button[data-action]');
      if (!control || !actions.includes(control.dataset.action)) return;
      const record = records[Number(control.closest('tr').dataset.index)];
      if (!record) return;
      if (control.dataset.action === 'edit') {
        for (const key of ['id', 'ruleType', 'ruleKey', 'matchPattern', 'targetPath', 'priority', 'status']) {
          edit.elements[key].value = record[key] ?? '';
        }
        if (!edit.elements.matchPattern.value) edit.elements.matchPattern.value = record.pattern || '';
        edit.elements.ruleKey.focus();
        return;
      }
      run(async () => {
        if (control.dataset.action === 'toggle') {
          await request('status', {id: record.id, status: record.status ? 0 : 1});
        } else {
          const delta = control.dataset.action === 'up' ? -1 : 1;
          await request('sort', {items: [{id: record.id, priority: record.priority + delta}]});
        }
        await reload();
        status.textContent = '已发布路由变更';
      });
    });

    root.querySelector('[data-rule-validate]').addEventListener('click', () => run(async () => {
      const result = await request('validate');
      warnings.replaceChildren();
      for (const warning of result.data.warnings) {
        const item = document.createElement('li');
        item.textContent = `${warning.ruleKey} · ${warning.warning}`;
        warnings.append(item);
      }
      status.textContent = result.data.routeRefreshError || `共 ${result.data.warningCount} 条提示`;
    }));

    root.querySelector('[data-rule-refresh]').addEventListener('click', () => run(async () => {
      const result = await request('refresh', {});
      await reload();
      status.textContent = `已同步 ${result.syncedRouteRules} 条默认规则并重载路由`;
    }));

    await run(reload);
  }

  for (const root of document.querySelectorAll('[data-route-rule-panel]:not([data-route-rule-ready])')) {
    root.dataset.routeRuleReady = 'true';
    mount(root).catch(error => { root.querySelector('[data-rule-status]').textContent = error.message; });
  }
})();
