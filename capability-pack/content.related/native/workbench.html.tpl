<section id="{{PLUGIN_DOM_ID_BASE}}">
  <h2>相关推荐</h2>
  <p role="status"></p>
  <table class="layui-table"><caption>关系统计与规则配置</caption><tbody data-stats></tbody></table>
  <table class="layui-table"><caption>关系类型</caption><thead><tr><th>类型</th><th>总数</th><th>启用</th><th>停用</th><th>平均权重</th></tr></thead><tbody data-types></tbody></table>
  <form data-relation>
    <input type="hidden" name="id" value="0">
    <label>来源 ID <input name="sourceContentId" type="number" min="1" required></label>
    <label>目标 ID <input name="relatedContentId" type="number" min="1" required></label>
    <label>类型 <input name="relationType" value="manual"></label>
    <label>权重 <input name="weight" type="number" value="0"></label>
    <label>状态 <select name="status"><option value="1">启用</option><option value="0">停用</option></select></label>
    <button type="submit">保存关系</button><button type="reset">新建关系</button>
  </form>
  <form data-filter>
    <label>来源 ID <input name="sourceContentId" type="number" min="1"></label>
    <label>目标 ID <input name="relatedContentId" type="number" min="1"></label>
    <label>类型 <input name="relationType"></label>
    <label>状态 <select name="status"><option value="">全部</option><option value="1">启用</option><option value="0">停用</option></select></label>
    <button type="submit">筛选</button>
  </form>
  <table class="layui-table"><caption>推荐关系</caption><thead><tr><th>来源</th><th>目标</th><th>类型</th><th>权重</th><th>状态</th><th>操作</th></tr></thead><tbody data-rows></tbody></table>
  <form data-rules>
    <label>来源内容 ID <input name="contentId" type="number" min="1"></label>
    <label>单篇数量 <input name="limit" type="number" min="1" max="20"></label>
    <button type="submit">预览推荐</button>
    <button type="button" data-rebuild>重建规则</button>
  </form>
  <table class="layui-table"><caption>规则候选</caption><thead><tr><th>排名</th><th>目标</th><th>栏目</th><th>标签</th><th>专题</th><th>权重</th></tr></thead><tbody data-candidates></tbody></table>
</section>
<script>
(() => {
  const root = document.getElementById('{{PLUGIN_DOM_ID_BASE}}');
  const api = '/admin/api/plugin/{{PLUGIN_XID}}/related/';
  const panel = key => root.querySelector(`[data-${key}]`);
  const status = root.querySelector('[role=status]');
  const relation = panel('relation');
  async function request(path, body) {
    const response = await fetch(api + path, body ? {
      method: 'POST', headers: {'Content-Type': 'application/json'}, body: JSON.stringify(body)
    } : {});
    const result = await response.json();
    if (!response.ok || !result.result) throw new Error(result.message || '操作失败');
    return result;
  }
  function row(table, fields) {
    const tr = table.insertRow();
    for (const field of fields) tr.insertCell().textContent = field;
    return tr;
  }
  function button(text, click) {
    const control = document.createElement('button');
    control.type = 'button';
    control.textContent = text;
    control.addEventListener('click', click);
    return control;
  }
  async function refresh() {
    const params = new URLSearchParams(new FormData(panel('filter')));
    const [{data: stats}, {data: links}] = await Promise.all([request('stats'), request('list?' + params)]);
    for (const key of ['stats', 'types', 'rows']) panel(key).replaceChildren();
    const config = stats.ruleConfig;
    for (const fields of [['关系总数', stats.totalCount], ['启用关系', stats.enabledCount], ['手动 / 规则', `${stats.manualCount} / ${stats.ruleCount}`],
      ['单篇数量', config.ruleLimit], ['发布时刷新', config.publishRefreshLimit], ['重建来源上限', config.maxRebuildSources],
      ['栏目 / 标签 / 专题权重', `${config.categoryWeight} / ${config.tagWeight} / ${config.topicWeight}`]]) row(panel('stats'), fields);
    for (const type of stats.typeStats) row(panel('types'), [type.relationType, type.totalCount, type.enabledCount, type.disabledCount, type.avgWeight]);
    for (const link of links) {
      const tr = row(panel('rows'), [link.sourceTitle || link.sourceContentId, link.relatedTitle || link.relatedContentId,
        link.relationType, link.weight, link.status ? '启用' : '停用']);
      tr.insertCell().append(button('编辑', () => {
        for (const field of relation.elements) if (field.name && Object.hasOwn(link, field.name)) field.value = link[field.name];
        relation.elements.sourceContentId.focus();
      }), button('移除', () => { if (confirm('移除此推荐关系？')) mutate('delete', {id: link.id}).catch(report); }));
    }
  }
  async function mutate(path, body, reset = false) {
    const result = await request(path, body);
    status.textContent = result.sources === undefined ? '已保存' : `重建 ${result.sources} 篇内容，写入 ${result.created} 条关系`;
    if (reset) relation.reset();
    await refresh();
  }
  function ruleInput() {
    const form = panel('rules').elements;
    return {contentId: Number(form.contentId.value), limit: Number(form.limit.value)};
  }
  const report = error => { status.textContent = error.message; };
  panel('filter').addEventListener('submit', event => { event.preventDefault(); refresh().catch(report); });
  relation.addEventListener('submit', event => {
    event.preventDefault();
    const body = Object.fromEntries(new FormData(relation));
    for (const key of ['id', 'sourceContentId', 'relatedContentId', 'weight', 'status']) body[key] = Number(body[key]);
    mutate('save', body, true).catch(report);
  });
  panel('rules').addEventListener('submit', async event => {
    event.preventDefault();
    try {
      const result = await request('rule/preview', ruleInput());
      panel('candidates').replaceChildren();
      for (const candidate of result.candidates) row(panel('candidates'), [candidate.rank, candidate.relatedTitle,
        candidate.categoryScore, candidate.tagScore, candidate.topicScore, candidate.weight]);
      status.textContent = `共 ${result.candidateCount} 条候选`;
    } catch (error) { report(error); }
  });
  panel('rebuild').addEventListener('click', () => {
    const body = ruleInput();
    if (body.contentId || confirm('按配置上限批量重建推荐规则？')) mutate('rebuild', body).catch(report);
  });
  refresh().catch(report);
})();
</script>
