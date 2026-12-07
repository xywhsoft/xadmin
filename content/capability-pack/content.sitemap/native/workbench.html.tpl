<section data-sitemap-panel data-xid="{{PLUGIN_XID}}">
  <h2>站点地图</h2>
  <p>
    <a href="/api/plugin/{{PLUGIN_XID}}/sitemap.xml">Sitemap</a>
    <a href="/api/plugin/{{PLUGIN_XID}}/sitemap-index.xml">Sitemap 索引</a>
    <a href="/api/plugin/{{PLUGIN_XID}}/rss.xml">RSS</a>
    <a href="/api/plugin/{{PLUGIN_XID}}/robots.txt">robots.txt</a>
  </p>
  <p role="status"></p>
  <form data-refresh>
    <label>刷新行数 <input name="limit" type="number" min="1"></label>
    <button>预览刷新</button><button type="button" data-confirm disabled>确认刷新</button>
  </form>
  <table class="layui-table"><tbody data-summary></tbody></table>
  <table class="layui-table">
    <thead><tr><th>缓存文件</th><th>大小</th><th>生成时间</th></tr></thead>
    <tbody data-files></tbody>
  </table>
  <form data-filter>
    <label>内容 ID <input name="contentId" type="number" min="1"></label>
    <label>内容状态 <input name="status" type="number"></label>
    <label>条目数 <input name="limit" type="number" min="1"></label>
    <button>筛选</button>
  </form>
  <table class="layui-table">
    <thead><tr><th>内容 ID</th><th>标题</th><th>地址</th><th>状态</th></tr></thead>
    <tbody data-entries></tbody>
  </table>
</section>
<script src="/plugin-static/{{PLUGIN_XID}}/content-packs/content.sitemap/native/workbench.js"></script>
