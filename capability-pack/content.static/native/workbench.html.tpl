<div class="layui-fluid" data-static-workbench data-plugin="{{PLUGIN_XID}}">
  <div class="layui-card">
    <h2 class="layui-card-header">静态化管理</h2>
    <div class="layui-card-body">
      <button type="button" class="layui-btn layui-btn-primary" data-static-refresh>刷新</button>
      <p role="status" data-static-status></p>
      <div data-static-summary></div>
    </div>
  </div>
  <div class="layui-card">
    <h3 class="layui-card-header">输出规则</h3>
    <div class="layui-card-body">
      <form data-static-rule>
        <input name="id" type="hidden">
        <label>名称 <input name="name" maxlength="240" required></label>
        <label>路径模板 <input name="pathPattern" maxlength="240" placeholder="/articles/{slug}.html"></label>
        <label>页面模板 <input name="templateName" maxlength="240" placeholder="detail"></label>
        <label>状态 <select name="status"><option value="1">启用</option><option value="0">停用</option></select></label>
        <button type="submit" class="layui-btn">保存规则</button>
        <button type="button" class="layui-btn layui-btn-primary" data-static-preview-rule>预览路径</button>
        <button type="reset" class="layui-btn layui-btn-primary">新建</button>
      </form>
      <div data-static-rules></div>
    </div>
  </div>
  <div class="layui-card">
    <h3 class="layui-card-header">生成与清理</h3>
    <div class="layui-card-body">
      <form data-static-operation>
        <label>内容 ID <input name="targetId" type="number" min="1"></label>
        <label>规则 ID <input name="ruleId" type="number" min="0"></label>
        <label>输出路径 <input name="path" maxlength="240"></label>
        <button type="submit" value="generate" class="layui-btn">生成</button>
        <button type="submit" value="clean" class="layui-btn layui-btn-danger">清理产物</button>
        <button type="submit" value="task/retry-failed" class="layui-btn layui-btn-primary">重试失败任务</button>
      </form>
      <h4>生成任务</h4><div data-static-jobs></div>
      <h4>静态产物</h4><div data-static-artifacts></div>
      <details><summary>操作详情</summary><pre data-static-diagnostics></pre></details>
    </div>
  </div>
</div>
<script src="/plugin-static/{{PLUGIN_XID}}/content-packs/content.static/native/workbench.js"></script>
