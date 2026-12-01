<section data-form-workbench data-xid="{{PLUGIN_XID}}">
  <h2>内容表单</h2>
  <nav aria-label="表单管理">
    <button type="button" data-open="definitions">表单定义</button>
    <button type="button" data-open="submissions">提交记录</button>
    <button type="button" data-open="notifications">通知记录</button>
  </nav>
  <p role="status"></p>
  <div data-panel="definitions">
    <form data-definition>
      <input type="hidden" name="id">
      <label>表单 Key <input name="formKey" required></label>
      <label>标题 <input name="title" required></label>
      <label>内容 ID <input name="contentId" type="number" min="0" value="0"></label>
      <label>状态 <select name="status"><option value="1">启用</option><option value="0">停用</option></select></label>
      <label>表单结构 <textarea name="schemaJson" rows="8" cols="60">{}</textarea></label>
      <button>保存表单</button>
      <button type="button" data-new>新建表单</button>
    </form>
    <details>
      <summary>字段设计器</summary>
      <form data-designer>
        <label>字段名 <input name="name" required></label>
        <label>显示名称 <input name="label"></label>
        <label>类型 <select name="type">
          <option>text</option><option>textarea</option><option>email</option><option>url</option><option>number</option>
          <option>integer</option><option>boolean</option><option>checkbox</option><option>select</option><option>array</option><option>object</option>
        </select></label>
        <label>占位提示 <input name="placeholder"></label>
        <label>最小值 <input name="min" type="number" step="any"></label>
        <label>最大值 <input name="max" type="number" step="any"></label>
        <label>正则规则 <input name="pattern"></label>
        <label>选项（逗号分隔） <input name="options"></label>
        <label><input type="checkbox" name="required">必填</label>
        <button>应用字段</button>
        <button type="button" data-add-field>新增字段</button>
        <button type="button" data-format>格式化并检查</button>
      </form>
      <ul data-preview></ul>
    </details>
    <table class="layui-table" data-table><thead></thead><tbody></tbody></table>
  </div>
  <div data-panel="submissions" hidden>
    <form data-filter>
      <label>表单 ID <input name="formId" type="number" min="1"></label>
      <label>内容 ID <input name="contentId" type="number" min="1"></label>
      <label>状态 <select name="status"><option value="">全部</option><option value="0">关闭</option><option value="1">待处理</option><option value="2">已处理</option></select></label>
      <button>筛选</button>
      <button type="reset">清空筛选</button>
      <button type="button" data-stats>统计</button>
      <button type="button" data-export>导出提交</button>
    </form>
    <table class="layui-table" data-table><thead></thead><tbody></tbody></table>
    <div data-report></div>
  </div>
  <div data-panel="notifications" hidden>
    <form data-filter>
      <label>表单 ID <input name="formId" type="number" min="1"></label>
      <label>内容 ID <input name="contentId" type="number" min="1"></label>
      <label>状态 <select name="status"><option value="">全部</option><option value="0">未读</option><option value="1">已读</option></select></label>
      <label>事件 <input name="event"></label>
      <button>筛选</button>
      <button type="reset">清空筛选</button>
      <button type="button" data-stats>统计</button>
    </form>
    <table class="layui-table" data-table><thead></thead><tbody></tbody></table>
    <div data-report></div>
  </div>
</section>
<script src="/plugin-static/{{PLUGIN_XID}}/content-packs/content.form/native/workbench.js"></script>
