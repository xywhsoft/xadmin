function modelPost(body) {
	return ContentApi.request('/admin/content/save', {method:'POST', headers:{'Content-Type':'application/json'}, body:JSON.stringify(body)});
}

function modelDifferences(before, after) {
	var rows = [];
	function walk(a, b, path) {
		if (JSON.stringify(a) === JSON.stringify(b)) return;
		if (a && b && typeof a === 'object' && typeof b === 'object') {
			new Set(Object.keys(a).concat(Object.keys(b))).forEach(function(k) {
				walk(a[k], b[k], path ? path + '.' + k : k);
			});
		} else {
			rows.push(path + '  ' + (JSON.stringify(a) || '∅') + ' → ' + (JSON.stringify(b) || '∅'));
		}
	}
	walk(before, after, '');
	return rows.join('\n') || '没有差异';
}

function renderMigration(preview) {
	var data = preview.result, spec = preview.spec;
	$('generate_preflight').innerText = '上次预检 · ' + (data.engine || '未生成') + '\n' +
		(data.items || []).map(function(i) { return i.message; }).filter(Boolean).join('\n');
	$('generate_output').innerText = 'plugin/' + (spec.generatedPluginXid || spec.xid) + '/\n' +
		(data.engine === 'native-core' ? ['plugin.json','generated/model.inc','generated/assets.inc','runtime/migration.plan.json'].concat(data.sources || []).join('\n') : '兼容模型请核对生成历史');
	$('generate_database').innerText = (data.columns || []).map(function(c) {
		return ({add:'新增',keep:'保留',conflict:'类型冲突'})[c.action] + '  ' + c.column + '  ' +
			(c.currentType && c.action === 'conflict' ? c.currentType + ' → ' : '') + c.affinity;
	}).join('\n') || '没有自定义列变更计划';
	$('generate_capabilities').innerText = (spec.capabilities || []).filter(c => c.enabled !== false).map(c => c.key).join(', ') || '无';
	renderAcceptancePaths(data.items, spec.generatedPluginXid || spec.xid);
}

async function loadModelHistory() {
	var versions = $('model_versions'), deleted = $('deleted_models');
	versions.replaceChildren();
	deleted.replaceChildren();
	$('model_prior').textContent = '';
	$('model_changes').textContent = '';
	if (contentState.xid) {
		var list = await ContentApi.getRevisions(contentState.xid);
		(list.data || []).forEach(r => versions.add(new Option('修订 ' + r.revision + ' ' + (r.note || ''), r.revision)));
	}
	var trash = await ContentApi.request('/admin/content/revisions?deleted=1');
	(trash.data || []).forEach(r => deleted.add(new Option(r.xid, JSON.stringify(r))));
	$('model_undelete').disabled = !deleted.value;
	$('model_restore').disabled = $('model_compare').disabled = !versions.value;
}
$('model_compare').onclick = async function() {
	var snapshot = editorSnapshot();
	if (!snapshot) return;
	var prior = await ContentApi.request('/admin/content/revisions?xid=' + encodeURIComponent(contentState.xid) + '&revision=' + $('model_versions').value);
	if (!prior.result) return alert(prior.message);
	$('model_prior').textContent = JSON.stringify(prior.data, null, 2);
	$('model_changes').textContent = modelDifferences(prior.data, snapshot.spec);
};
async function restoreModel(payload) {
	if (!confirm('将恢复模型并重新加载编辑器，未保存的表单会被丢弃。确认继续？')) return;
	var ret = await modelPost(payload);
	if (!ret.result) return alert(ret.message);
	location.assign('/admin/view/content/editor?xid=' + encodeURIComponent(ret.data.xid));
}
$('model_restore').onclick = function() {
	return restoreModel({spec:{xid:contentState.xid}, expectedRevision:contentState.revision, restoreRevision:Number($('model_versions').value)});
};
$('model_undelete').onclick = function() {
	var row = JSON.parse($('deleted_models').value);
	return restoreModel({xid:row.xid, undeleteRevision:row.revision});
};
$('model_copy').onclick = function() {
	var snapshot = editorSnapshot();
	if (!snapshot) return;
	var id = prompt('新模型标识', snapshot.spec.xid + '.copy');
	if (!id || id === snapshot.spec.xid) return;
	var spec = Object.assign({}, snapshot.spec, {xid:id, name:id, generatedPluginXid:id, title:snapshot.spec.title + ' 副本'});
	applyModelTemplate(spec, spec.title);
};
$('model_export').onclick = function() {
	var snapshot = editorSnapshot();
	if (!snapshot) return;
	var a = document.createElement('a');
	a.href = URL.createObjectURL(new Blob([JSON.stringify(snapshot.spec,null,2)],{type:'application/json'}));
	a.download = snapshot.spec.xid + '.json';
	a.click();
	setTimeout(() => URL.revokeObjectURL(a.href), 1000);
};
$('model_import').onchange = async function() {
	if (!this.files.length) return;
	var file = this.files[0];
	this.value = '';
	if (!confirm('载入文件将替换当前表单，保存后才会写入数据库。继续？')) return;
	setTab('advanced');
	$('spec_unlock').click();
	$('advanced_spec').value = await file.text();
	await $('spec_apply').onclick();
};
