<section data-redirect-panel data-xid="{{PLUGIN_XID}}">
  <h2>跳转规则</h2>
  <p role="status"></p>
  <form data-filter>
    <label>来源路径 <input name="sourcePath"></label>
    <label>目标 URL <input name="targetUrl"></label>
    <label>状态 <select name="status"><option value="">全部</option><option value="1">启用</option><option value="0">停用</option></select></label>
    <button>筛选</button>
  </form>
  <table class="layui-table">
    <thead><tr><th>来源路径</th><th>目标 URL</th><th>状态码</th><th>状态</th><th>命中次数</th><th>最近命中</th><th>操作</th></tr></thead>
    <tbody data-rules></tbody>
  </table>
  <button type="button" data-prev>上一页</button><span data-page></span><button type="button" data-next>下一页</button>
  <form data-edit>
    <input name="id" type="hidden">
    <label>来源路径 <input name="sourcePath" required></label>
    <label>目标 URL <input name="targetUrl" required></label>
    <label>状态码 <select name="statusCode"><option>301</option><option>302</option></select></label>
    <label>状态 <select name="status"><option value="1">启用</option><option value="0">停用</option></select></label>
    <button>保存</button><button type="reset">新建</button>
  </form>
  <form data-import>
    <label>规则 JSON <textarea name="items" rows="5" required placeholder='[{"sourcePath":"/old","targetUrl":"/new","statusCode":301,"status":1}]'></textarea></label>
    <button>预览导入</button><button type="button" data-confirm disabled>确认导入</button>
  </form>
  <table class="layui-table"><thead><tr><th>行</th><th>来源路径</th><th>目标 URL</th><th>结果</th><th>提示</th></tr></thead><tbody data-report></tbody></table>
  <section data-route-rule-panel data-xid="{{PLUGIN_XID}}"></section>
</section>
<script src="/plugin-static/{{PLUGIN_XID}}/content-packs/content.redirect/native/workbench.js"></script>
<script src="/plugin-static/{{PLUGIN_XID}}/content-packs/route-rules.js"></script>
