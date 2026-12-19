<section data-media-workbench data-xid="{{PLUGIN_XID}}">
  <h2>媒体资源</h2>
  <button type="button" data-health>检查媒体引用与重复来源</button>
  <p role="status"></p>
  <form data-asset>
    <input type="hidden" name="id">
    <label>标题 <input name="title"></label>
    <label>附件 XID <input name="attachmentXid"></label>
    <button type="button" data-fill>读取附件</button>
    <button type="button" data-upload>上传附件</button>
    <label>资源 URL <input name="url" required placeholder="/uploads/photo.png"></label>
    <label>MIME <input name="mime"></label>
    <label>扩展名 <input name="ext"></label>
    <label>大小（字节） <input type="number" name="size" min="0"></label>
    <label>宽度 <input type="number" name="width" min="0"></label>
    <label>高度 <input type="number" name="height" min="0"></label>
    <button type="button" data-detect>识别图片尺寸</button>
    <label><input type="checkbox" name="enabled" checked>启用</label>
    <button>保存资源</button>
    <button type="reset">新建资源</button>
  </form>
  <form data-filter>
    <label>MIME <input name="mime"></label>
    <label>状态 <select name="status"><option value="">全部</option><option value="1">启用</option><option value="0">停用</option></select></label>
    <button>筛选资源</button>
    <button type="reset">清空筛选</button>
  </form>
  <div>
    <label>批量操作 <select data-batch-action><option value="enable">启用</option><option value="disable">停用</option><option value="delete">删除</option></select></label>
    <button type="button" data-batch>执行所选资源</button>
  </div>
  <div data-assets></div>
  <form data-refs>
    <label>媒体 ID <input type="number" name="mediaId" min="1" placeholder="留空查看全部"></label>
    <button>查看引用</button>
  </form>
  <div data-results></div>
</section>
<script src="/plugin-static/{{PLUGIN_XID}}/content-packs/content.media/native/workbench.js"></script>
