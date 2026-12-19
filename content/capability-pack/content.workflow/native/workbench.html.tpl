<div class="layui-fluid" data-workflow-workbench data-plugin="{{PLUGIN_XID}}">
  <div class="layui-card">
    <h2 class="layui-card-header">审核流程</h2>
    <div class="layui-card-body">
      <button type="button" class="layui-btn layui-btn-primary" data-workflow-refresh>刷新</button>
      <p role="status" data-workflow-status></p>
      <div data-workflow-summary></div>
      <details><summary>流转规则</summary><div data-workflow-plan></div></details>
    </div>
  </div>
  <div class="layui-card">
    <h3 class="layui-card-header">处理内容</h3>
    <div class="layui-card-body">
      <form data-workflow-action>
        <label>内容 ID <input name="id" type="number" min="1" required></label>
        <label>动作 <select name="action">
          <option value="submit">提交</option><option value="approve">通过</option><option value="reject">驳回</option>
          <option value="transfer">转交（需原因）</option><option value="remind">催办</option>
          <option value="publish">发布</option><option value="offline">下线</option><option value="schedule">定时发布</option>
        </select></label>
        <label>指派对象 ID <input name="assigneeId" type="number" min="1"></label>
        <label>原因 <input name="reason" type="text" maxlength="5000"></label>
        <label>发布时间 <input name="publishAt" type="datetime-local"></label>
        <button type="submit" class="layui-btn">执行</button>
      </form>
      <div data-workflow-action-result></div>
      <form data-workflow-run>
        <label>处理上限 <input name="limit" type="number" min="1" max="1000"></label>
        <button type="submit" class="layui-btn layui-btn-primary">发布到期内容</button>
      </form>
    </div>
  </div>
  <div class="layui-card">
    <h3 class="layui-card-header">待办、日志与通知</h3>
    <div class="layui-card-body">
      <form data-workflow-filter>
        <label>内容 ID <input name="contentId" type="number" min="1"></label>
        <label>指派对象 ID <input name="assigneeId" type="number" min="1"></label>
        <label>动作 <input name="action" type="text"></label>
        <label>内容状态 <input name="status" type="number" min="0"></label>
        <label>通知 <select name="readStatus"><option value="">全部</option><option value="0">未读</option><option value="1">已读</option></select></label>
        <button type="submit" class="layui-btn layui-btn-primary">筛选</button>
      </form>
      <h4>待办</h4><div data-workflow-todo></div>
      <h4>流转日志</h4><div data-workflow-log></div>
      <h4>通知</h4><div data-workflow-notifications></div>
      <details><summary>接口诊断</summary><pre data-workflow-diagnostics></pre></details>
    </div>
  </div>
</div>
<script src="/plugin-static/{{PLUGIN_XID}}/content-packs/content.workflow/native/workbench.js"></script>
