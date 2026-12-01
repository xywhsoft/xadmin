<section data-sensitive-panel data-xid="{{PLUGIN_XID}}">
  <h2>敏感词管理</h2>
  <p role="status"></p>
  <h3>词库</h3>
  <form data-dictionary>
    <label>分组 <input name="groupKey"></label>
    <label>状态 <select name="status"><option value="">全部</option><option value="1">启用</option><option value="0">停用</option></select></label>
    <button>筛选</button>
  </form>
  <table class="layui-table"><thead><tr><th>词语</th><th>范围</th><th>分组</th><th>等级</th><th>替换词</th><th>状态</th><th>操作</th></tr></thead><tbody data-words></tbody></table>
  <button type="button" data-prev>上一页</button><span data-page></span><button type="button" data-next>下一页</button>
  <form data-edit>
    <input name="id" type="hidden">
    <label>词语 <input name="word" required></label>
    <label>范围 <select name="scope"><option value="content">内容</option><option value="comment">评论</option><option value="check">检测</option><option value="all">全部</option></select></label>
    <label>分组 <input name="groupKey" value="default"></label>
    <label>等级 <input name="level" type="number" value="1" min="1"></label>
    <label>替换词 <input name="replacement"></label>
    <label>状态 <select name="status"><option value="1">启用</option><option value="0">停用</option></select></label>
    <button>保存</button><button type="reset">新建</button>
  </form>
  <form data-import>
    <label>词库 JSON <textarea name="items" rows="4" required placeholder='["词语",{"word":"短语","scope":"all","status":1}]'></textarea></label>
    <button>预览导入</button><button type="button" data-confirm disabled>确认导入</button>
  </form>
  <table class="layui-table"><thead><tr><th>词语</th><th>范围</th><th>结果</th><th>原因</th></tr></thead><tbody data-import-result></tbody></table>
  <h3>检测</h3>
  <form data-check>
    <label>字段 <input name="field" value="title" required></label>
    <label>待检测文本 <textarea name="text" rows="3" required></textarea></label>
    <button>检测</button>
  </form>
  <table class="layui-table"><thead><tr><th>词语</th><th>字段</th><th>等级</th><th>匹配方式</th></tr></thead><tbody data-check-result></tbody></table>
  <h3>命中日志</h3>
  <dl data-summary></dl>
  <table class="layui-table"><thead><tr><th>近期高频词</th><th>命中数</th></tr></thead><tbody data-top-words></tbody></table>
  <table class="layui-table"><thead><tr><th>近期高频分组</th><th>命中数</th></tr></thead><tbody data-top-groups></tbody></table>
  <form data-log-filter>
    <label>目标 <input name="targetType"></label>
    <label>目标 ID <input name="targetId" type="number" min="1"></label>
    <label>词语 <input name="word"></label>
    <label>字段 <input name="fieldName"></label>
    <label>行数 <input name="limit" type="number" min="1"></label>
    <button>筛选日志</button>
  </form>
  <table class="layui-table"><thead><tr><th>目标</th><th>目标 ID</th><th>词语</th><th>字段</th><th>操作</th></tr></thead><tbody data-logs></tbody></table>
  <form data-cleanup>
    <label>保留天数 <input name="keepDays" type="number" min="1"></label>
    <label>单次清理上限 <input name="limit" type="number" min="1"></label>
    <button>清理历史日志</button>
  </form>
</section>
<script src="/plugin-static/{{PLUGIN_XID}}/content-packs/content.sensitive/native/workbench.js"></script>
