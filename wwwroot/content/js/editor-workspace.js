/* Session storage isolates drafts by tab. Loading a draft never changes the
 * server-side revision or automatically publishes the model. */
var draftVersion = 0, draftTimer, draftDirty = false;
function draftKey() { return 'content.draft.v1.' + (contentState.xid || '@new'); }
function draftAvailable() {
    try {
        var saved = JSON.parse(sessionStorage.getItem(draftKey()));
        if (!saved) return;
        $('draft_status').textContent = '本标签页草稿 · ' + saved.spec.title + ' · ' + new Date(saved.time).toLocaleString() +
            (saved.revision !== (contentState.revision || 0) ? ' · 服务器已有更新，请先比较' : '');
        $('draft_restore').hidden = $('draft_drop').hidden = false;
    } catch { $('draft_status').textContent = '当前浏览器无法读取草稿'; }
}
function stashDraft() {
    if (!draftDirty) return;
    try {
        var draft = {time:Date.now(), revision:contentState.revision || 0, spec:buildSpec(),
            field:formData('content_field_form'), selected:contentState.selectedField,
            json:$('advanced_spec').readOnly ? null : $('advanced_spec').value};
        sessionStorage.setItem(draftKey(), JSON.stringify(draft));
        draftDirty = false;
        draftAvailable();
    } catch { $('draft_status').textContent = '暂存失败，请导出 JSON 后再离开'; }
}
function markDraft() {
    draftDirty = true;
    draftVersion++;
    clearTimeout(draftTimer);
    draftTimer = setTimeout(stashDraft, 450);
}
function clearDraft() {
    clearTimeout(draftTimer);
    draftDirty = false;
    try { sessionStorage.removeItem(draftKey()); } catch {}
    $('draft_restore').hidden = $('draft_drop').hidden = true;
    $('draft_status').textContent = '当前标签页暂无草稿';
}
$('draft_restore').onclick = function() {
    var draft = JSON.parse(sessionStorage.getItem(draftKey()));
    if (!draft) return;
    if (draft.revision !== (contentState.revision || 0)) {
        setTab('history');
        $('model_prior').textContent = JSON.stringify(draft.spec, null, 2);
        $('model_changes').textContent = modelDifferences(buildSpec(), draft.spec);
        $('draft_status').textContent = '修订冲突，已展示草稿差异，未覆盖当前模型';
        return;
    }
    resetSpec();
    applyModelTemplate(draft.spec, '本地草稿');
    if (draft.selected >= 0 && draft.spec.fields[draft.selected]) {
        selectField(draft.selected);
        var form = document.querySelector('[lay-filter="content_field_form"]');
        Object.entries(draft.field).forEach(function(pair) {
            var el = form.elements[pair[0]];
            if (!el) return;
            if (el.type === 'checkbox') el.checked = pair[1]; else el.value = pair[1];
        });
        renderFieldOptions(draft.field.options);
        if (layuiForm) layuiForm.render();
    }
    if (draft.json !== null) {
        setTab('advanced');
        $('spec_unlock').click();
        $('advanced_spec').value = draft.json;
    }
    $('draft_status').textContent = '已恢复草稿，尚未保存到服务器';
};
$('draft_drop').onclick = clearDraft;
document.addEventListener('input', function(e) {
    if (e.isTrusted && !e.target.closest('.migration')) markDraft();
});
document.addEventListener('change', function(e) {
    if (e.isTrusted && !e.target.closest('.migration')) markDraft();
});
document.addEventListener('click', function(e) {
    if (e.target.closest('#field_new,#field_delete,#field_up,#field_down,#field_copy,#field_apply,#spec_apply,#content_template,.layui-form-checkbox,.layui-form-switch,.layui-form-select dd')) markDraft();
});
window.addEventListener('pagehide', stashDraft);
if (!contentState.xid) draftAvailable();

function layoutPreview() {
    var box = $('layout_preview'), view = $('layout_view').value, phone = $('layout_phone').checked;
    var spec = buildSpec(), fields = spec.fields.filter(function(f) {
        if (view === 'form') return f.showInForm !== false;
        if (f.public === false) return false;
        var names = view === 'list' ? spec.pages.publicListFields : spec.pages.detailFields;
        if (names && names.length) return String(names).split(',').map(s => s.trim()).includes(f.name);
        return view === 'list' ? f.list !== false : f.detail !== false;
    });
    box.replaceChildren();
    box.style.maxWidth = phone ? '365px' : '100%';
    box.style.background = spec.pages.theme === 'ink' ? '#faf8f1' : spec.pages.theme === 'grove' ? '#edf6f3' : '#f4f7fa';
    var table = document.createElement('table'), header = table.insertRow(), example = table.insertRow();
    fields.forEach(function(field) {
        var title = field.title || field.name, sample = String(field.defaultValue ?? field.placeholder ?? field.name);
        if (view === 'list') {
            header.insertCell().textContent = title;
            example.insertCell().textContent = sample;
        } else {
            var label = document.createElement('label');
            label.style.gridColumn = 'span ' + (phone ? 12 : Math.min(12, Math.max(1, Number(field.layoutSpan) || 12)));
            label.textContent = title + (field.required ? ' *' : '');
            if (view === 'form') {
                var input = document.createElement('input');
                input.disabled = true;
                input.placeholder = sample;
                label.append(input);
            } else label.append(document.createElement('br'), sample);
            box.append(label);
        }
    });
    if (view === 'list') box.append(table);
    if (!fields.length) box.textContent = '没有可预览的字段';
}
$('layout_view').onchange = $('layout_phone').onchange = layoutPreview;
$('page_theme').addEventListener('change', layoutPreview);

var migrationPlan, migrationSerial = 0;
function migrationReset() {
    migrationSerial++;
    migrationPlan = null;
    $('migration_apply').disabled = true;
    $('migration_result').textContent = '';
}
function migrationFields() {
    var choice = $('migration_field');
    choice.replaceChildren();
    contentState.fields.forEach(function(field, i) { choice.add(new Option(field.name, i)); });
    choice.onchange();
}
$('migration_field').onchange = function() {
    migrationReset();
    var field = contentState.fields[this.value];
    $('migration_key').value = field ? field.storage?.key || field.name : '';
};
$('migration_key').oninput = migrationReset;
$('migration_try').onclick = async function() {
    migrationReset();
    var snapshot = editorSnapshot(), serial = migrationSerial;
    if (!snapshot) return;
    var index = Number($('migration_field').value), key = $('migration_key').value.trim();
    var source = JSON.stringify(snapshot.spec), field = snapshot.spec.fields[index];
    if (!field || !key) return;
    field.storage = Object.assign({}, field.storage, {key:key});
    var result = await ContentApi.preflight(snapshot.spec);
    if (serial !== migrationSerial) return;
    var col = result.data?.columns?.find(c => c.field === field.name);
    if (!result.result || result.data.status !== 'ok' || !col) {
        $('migration_result').textContent = result.data?.items?.filter(i => i.level === 'error').map(i => i.message).join(' ') ||
            result.message || '基础列或兼容引擎不支持自定义列迁移';
        return;
    }
    $('migration_result').textContent = (col.action === 'keep' ? '复用已有列 ' : '新增列 ') + col.column + ' · ' + col.affinity;
    migrationPlan = {source:source, index:index, field:field};
    $('migration_apply').disabled = false;
};
$('migration_apply').onclick = function() {
    if (!migrationPlan || JSON.stringify(buildSpec()) !== migrationPlan.source) {
        migrationReset();
        $('migration_result').textContent = '表单已变化，请重新预检';
        return;
    }
    contentState.fields[migrationPlan.index] = migrationPlan.field;
    selectField(migrationPlan.index);
    contentState.preview = null;
    migrationReset();
    $('migration_result').textContent = '已更新存储键，保存并生成后生效';
    markDraft();
    updateGeneratePanel();
};

var siteCatalog = new Map();
function drawSite(pages) {
    const box = $('site_canvas');
    const ids = pages.siteModels.slice();
    const key = JSON.stringify([ids, pages.siteLayout, pages.siteLimit, siteCatalog.size]);
    if (box.dataset.key === key) return;
    box.dataset.key = key;
    box.replaceChildren();
    box.dataset.layout = pages.siteLayout;
    function move(from, to) {
        if (from < 0 || from >= ids.length || to >= ids.length) return;
        const id = ids.splice(from, 1)[0];
        if (to >= 0) ids.splice(to, 0, id);
        $('page_site_models').value = ids.join(', ');
        readPageControls();
        markDraft();
    }
    ids.forEach((id, index) => {
        const model = siteCatalog.get(id), card = document.createElement('article');
        card.draggable = true;
        card.dataset.model = id;
        const label = document.createElement('strong');
        label.textContent = model?.title || id;
        const meta = document.createElement('p');
        meta.textContent = id + ' · 最近 ' + pages.siteLimit + ' 条 · ' +
            (!model ? '未找到' : model.appliedRevision ? '已应用修订 ' + model.appliedRevision : '尚未应用');
        card.append(label, meta);
        for (const [text,to,off] of [['前移',index-1,!index],['后移',index+1,index===ids.length-1],['移除',-1,false]]) {
            const button = document.createElement('button');
            button.type = 'button';
            button.disabled = off;
            button.textContent = text;
            button.onclick = () => move(index, to);
            card.append(button);
        }
        card.ondragstart = e => e.dataTransfer.setData('application/x-content-block', String(index));
        card.ondragover = e => e.preventDefault();
        card.ondrop = e => {
            e.preventDefault();
            const from = e.dataTransfer.getData('application/x-content-block');
            if (from) move(Number(from), index);
        };
        box.append(card);
    });
}
