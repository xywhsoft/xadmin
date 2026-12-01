<section data-search-panel data-xid="{{PLUGIN_XID}}">
  <h2>内容搜索</h2>
  <p role="status"></p>
  <dl data-index-status></dl>
  <form data-query>
    <label>搜索词 <input name="q" required></label>
    <label>栏目 ID <input name="categoryId" type="number" min="1"></label>
    <label>每页条数 <input name="limit" type="number" min="1" value="20"></label>
    <label>查询范围 <select name="scope"><option value="admin">后台</option><option value="public">前台</option></select></label>
    <button>查询</button>
  </form>
  <p data-query-info></p>
  <dl data-weights></dl>
  <table class="layui-table">
    <thead><tr><th>内容</th><th>摘要</th><th>总分</th><th>基础</th><th>短语</th><th>词覆盖</th><th>中文二元词</th><th>新鲜度</th></tr></thead>
    <tbody data-results></tbody>
  </table>
  <button type="button" data-prev disabled>上一页</button><span data-page></span><button type="button" data-next disabled>下一页</button>
  <form data-rebuild>
    <label>重建偏移 <input name="offset" type="number" min="0" value="0"></label>
    <label>本批条数 <input name="limit" type="number" min="1"></label>
    <button>重建索引批次</button>
  </form>
  <p data-rebuild-result></p>
</section>
<script src="/plugin-static/{{PLUGIN_XID}}/content-packs/content.search/native/workbench.js"></script>
