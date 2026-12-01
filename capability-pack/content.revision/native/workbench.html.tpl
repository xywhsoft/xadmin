<section data-revision-workbench data-xid="{{PLUGIN_XID}}">
  <h2>内容版本</h2>
  <form data-filter>
    <label>内容 ID <input name="contentId" type="number" min="1"></label>
    <label>状态 <input name="status" type="number" min="0"></label>
    <label>操作 <input name="action" placeholder="save / import / restore"></label>
    <label>条数 <input name="limit" type="number" min="1"></label>
    <button>查询版本</button>
    <button type="reset">清空筛选</button>
    <button type="button" data-stats>版本统计</button>
  </form>
  <p role="status"></p>
  <div data-list></div>
  <div data-result></div>
</section>
<script src="/plugin-static/{{PLUGIN_XID}}/content-packs/content.revision/native/workbench.js"></script>
