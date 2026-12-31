<section data-transfer-workbench data-xid="{{PLUGIN_XID}}">
  <h2>导入导出</h2>
  <label>字段（逗号分隔，留空使用全部字段） <input data-fields></label>
  <button type="button" data-action="field-plan">查看字段计划</button>
  <fieldset data-import>
    <legend>导入</legend>
    <label>来源 <input data-source value="manual-json"></label>
    <label>冲突处理 <select data-mode><option value="insert">新增</option><option value="update">按 ID 更新</option><option value="skip">跳过已有 ID</option></select></label>
    <label>片内条数 <input data-batch type="number" min="1" max="1000" value="50"></label>
    <label>JSON 文件 <input data-file type="file" accept=".json,application/json"></label>
    <label>JSON 数组 <textarea data-items rows="8" cols="60">[]</textarea></label>
    <button type="button" data-action="stage">暂存载荷</button>
    <button type="button" data-action="preview">预检</button>
    <button type="button" data-action="commit">确认导入</button>
    <label>导入任务 ID <input data-replay type="number" min="1"></label>
    <button type="button" data-action="replay">载入失败行</button>
  </fieldset>
  <fieldset data-export>
    <legend>导出</legend>
    <label>本页条数 <input data-limit type="number" min="1" placeholder="默认上限"></label>
    <label>偏移 <input data-offset type="number" min="0" value="0"></label>
    <button type="button" data-action="export">导出 JSON</button>
    <button type="button" data-action="next" disabled>导出下一片</button>
  </fieldset>
  <fieldset>
    <legend>任务</legend>
    <label>状态筛选 <input data-status-filter></label>
    <label><input type="checkbox" data-full-jobs> 列表 JSON 包含完整报告和导出数据</label>
    <button type="button" data-action="import-jobs">导入任务</button>
    <button type="button" data-action="export-jobs">导出任务</button>
    <button type="button" data-action="stats">任务统计</button>
  </fieldset>
  <p role="status"></p>
  <div data-result></div>
</section>
<script src="/plugin-static/{{PLUGIN_XID}}/content-packs/content.import-export/native/workbench.js"></script>
