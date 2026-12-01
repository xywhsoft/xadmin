(() => {
  for (const root of document.querySelectorAll('[data-taxonomy]:not([data-ready])')) build(root);

  function build(root) {
    root.dataset.ready = 'true';
    const topic = root.dataset.taxonomy === 'topic';
    const term = topic ? '专题' : '标签';
    const name = topic ? 'title' : 'name';
    const description = topic ? 'summary' : 'description';
    const termId = topic ? 'topicId' : 'tagId';
    const modeFields = topic ? '<label>封面 <input name="cover"></label>' : '';
    const extraForm = topic ? `
      <form data-bind><label>专题 ID <input name="topicId" type="number" min="1" required></label>
      <label>内容 ID 列表 <input name="contentIds" placeholder="用逗号分隔"></label><button>替换专题内容</button></form>` : `
      <form data-bind><label>内容 ID <input name="contentId" type="number" min="1" required></label>
      <label>标签 ID 列表 <input name="tagIds" placeholder="用逗号分隔"></label>
      <label>新标签 <input name="tagNames" placeholder="用逗号分隔"></label><button>替换内容标签</button></form>
      <form data-merge><label>来源标签 ID <input name="sourceTagId" type="number" min="1" required></label>
      <label>目标标签 ID <input name="targetTagId" type="number" min="1" required></label>
      <label><input type="checkbox" name="deleteSource" checked> 删除来源标签</label><button>合并</button></form>`;
    root.insertAdjacentHTML('beforeend', `
      <p role="status"></p>
      <form data-edit><input type="hidden" name="id" value="0">
        <label>名称 <input name="${name}" required></label><label>别名 <input name="slug"></label>
        <label>说明 <input name="${description}"></label>${modeFields}
        <label>排序 <input name="sort" type="number" value="0"></label>
        <label>状态 <select name="status"><option value="1">启用</option><option value="0">停用</option></select></label>
        <button>保存</button><button type="reset">新建</button>
      </form>
      <table class="layui-table"><caption>统计</caption><tbody data-stats></tbody></table>
      <div><button type="button" data-batch="1">批量启用</button><button type="button" data-batch="0">批量停用</button></div>
      <table class="layui-table"><thead><tr><th>选择</th><th>ID</th><th>${term}</th><th>内容数</th><th>状态</th><th>操作</th></tr></thead><tbody data-terms></tbody></table>
      ${extraForm}
      <form data-link-filter><label>${term} ID <input name="${termId}" type="number" min="1"></label>
        <label>内容 ID <input name="contentId" type="number" min="1"></label><button>查询关联</button>
        ${topic ? '<button type="button" data-sort>保存顺序</button>' : ''}
      </form>
      <table class="layui-table"><thead><tr><th>${term}</th><th>内容</th><th>排序</th><th>操作</th></tr></thead><tbody data-links></tbody></table>`);

    const select = key => root.querySelector(`[data-${key}]`);
    const form = select('edit');
    const linkFilter = select('link-filter');
    const feedback = root.querySelector('[role=status]');
    let links = [];
    async function request(path, body) {
      const response = await fetch(root.dataset.api + path, body ? {
        method: 'POST', headers: {'Content-Type': 'application/json'}, body: JSON.stringify(body)
      } : {});
      const result = await response.json();
      if (!response.ok || !result.result) throw new Error(result.message || '操作失败');
      return result;
    }
    function row(table, cells) {
      const tr = table.insertRow();
      for (const value of cells) tr.insertCell().textContent = value;
      return tr;
    }
    function button(label, action) {
      const item = document.createElement('button');
      item.type = 'button';
      item.textContent = label;
      item.addEventListener('click', action);
      return item;
    }
    function renderLinks() {
      const table = select('links');
      table.replaceChildren();
      for (const [index, link] of links.entries()) {
        const actions = row(table, [link[topic ? 'topicTitle' : 'tagName'], link.contentTitle || link.contentId, link.sort]).insertCell();
        actions.append(button('解绑', () => change('unbind', {id: link.id})));
        if (topic && Number(linkFilter.elements[termId].value) > 0) {
          const move = next => {
            if (next < 0 || next >= links.length) return;
            [links[next], links[index]] = [links[index], links[next]];
            renderLinks();
          };
          actions.append(button('上移', () => move(index - 1)), button('下移', () => move(index + 1)));
        }
      }
    }
    async function refresh() {
      const filter = new URLSearchParams(new FormData(linkFilter));
      const [catalog, stats, related] = await Promise.all([request('list'), request('stats'), request('content/list?' + filter)]);
      const tallies = select('stats');
      const terms = select('terms');
      tallies.replaceChildren();
      terms.replaceChildren();
      for (const value of [['总数', stats.data.totalCount], ['已启用', stats.data.enabledCount], ['已停用', stats.data.disabledCount],
        ['关联数', stats.data.relationCount]]) row(tallies, value);
      for (const item of catalog.data) {
        const tr = row(terms, ['', item.id, item[name], item.contentCount, item.status ? '启用' : '停用']);
        const check = document.createElement('input');
        check.type = 'checkbox';
        check.value = item.id;
        check.setAttribute('aria-label', `选择${term} ${item.id}`);
        tr.cells[0].append(check);
        tr.insertCell().append(button('编辑', () => {
          for (const field of form.elements) if (field.name && Object.hasOwn(item, field.name)) field.value = item[field.name];
          form.elements[name].focus();
        }), button('删除', () => { if (confirm(`删除此${term}及关联？`)) change('delete', {id: item.id}); }));
      }
      links = related.data;
      renderLinks();
    }
    async function change(path, payload, reset) {
      try {
        const result = await request(path, payload);
        feedback.textContent = result.totalCount !== undefined ? `成功 ${result.successCount} 条，失败 ${result.failCount} 条` :
          result.movedCount !== undefined ? `移动 ${result.movedCount} 条，移除 ${result.deletedBindingCount} 条来源关联` :
          result.updatedCount !== undefined ? `已更新 ${result.updatedCount} 条顺序` : '已保存';
        if (reset) form.reset();
        await refresh();
      } catch (error) { feedback.textContent = error.message; }
    }
    const split = input => String(input).split(/[,，]/).map(value => value.trim()).filter(Boolean);
    function submit(element, action) {
      element.addEventListener('submit', event => { event.preventDefault(); action(Object.fromEntries(new FormData(element))); });
    }
    submit(form, body => {
      for (const key of ['id', 'sort', 'status']) body[key] = Number(body[key]);
      change('save', body, true);
    });
    submit(select('bind'), body => {
      if (topic) change('bind', {topicId: Number(body.topicId), contentIds: split(body.contentIds).map(Number)});
      else change('bind', {contentId: Number(body.contentId), tagIds: split(body.tagIds).map(Number), tagNames: split(body.tagNames)});
    });
    if (topic) select('sort').addEventListener('click', () => {
      if (links.length && Number(linkFilter.elements[termId].value) > 0) change('content/sort', {items: links.map((link, sort) => ({id: link.id, sort}))});
    });
    else submit(select('merge'), body => change('merge', {sourceTagId: Number(body.sourceTagId), targetTagId: Number(body.targetTagId), deleteSource: !!body.deleteSource}));
    for (const item of root.querySelectorAll('[data-batch]')) item.addEventListener('click', () => {
      const ids = Array.from(select('terms').querySelectorAll('input:checked'), input => Number(input.value));
      if (ids.length) change('batch-status', {ids, status: Number(item.dataset.batch)});
    });
    const report = error => { feedback.textContent = error.message; };
    submit(linkFilter, () => refresh().catch(report));
    refresh().catch(report);
  }
})();
