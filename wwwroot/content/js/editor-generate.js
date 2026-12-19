function loadRevisions(xid) {
	if (!xid) return;
	ContentApi.getRevisions(xid).then(function(ret) {
		if (!ret || !ret.result) {
			$('content_revisions').innerText = ret && ret.message ? ret.message : '修订加载失败';
			return;
		}
		var rows = ret && ret.data ? ret.data : [];
		$('content_revisions').innerHTML = rows.length ? rows.slice(0, 5).map(function(row) {
			return '修订 ' + row.revision + (row.note ? ': ' + esc(row.note) : '');
		}).join('<br>') : '暂无修订。';
	});
}

function loadGenerations(xid) {
	if (!xid) return;
	ContentApi.getGenerations(xid).then(function(ret) {
		if (!ret || !ret.result) {
			$('content_generations').innerText = ret && ret.message ? ret.message : '生成记录加载失败';
			return;
		}
		var rows = ret && ret.data ? ret.data : [];
		$('content_generations').innerHTML = rows.length ? rows.slice(0, 5).map(function(row) {
			return esc(row.status) + ' r' + row.targetRevision + ' -> ' + esc(row.pluginXid);
		}).join('<br>') : '暂无生成记录。';
	});
}

function renderAcceptancePaths(items, pluginXid) {
	var el = $('generate_acceptance');
	var rows = (items || []).filter(function(item) {
		return item && item.kind === 'acceptance';
	});
	function fillPath(path) {
		return String(path || '').replace(/\{pluginXid\}/g, pluginXid || '');
	}
	if (!el) return;
	if (!rows.length) {
		el.innerText = '未选择能力包，暂无额外验收路径。';
		return;
	}
	el.innerHTML = rows.map(function(item) {
		var apiPath = fillPath(item.apiPath);
		var viewPath = fillPath(item.viewPath);
		return '<div><strong>' + esc(item.packId || item.field || '-') + '</strong>'
			+ '<br>API: <code>' + esc(apiPath || '-') + '</code>'
			+ '<br>页面: <code>' + esc(viewPath || '-') + '</code></div>';
	}).join('<hr style="border:0;border-top:1px solid #e6e6e6;margin:8px 0;">');
}

function renderAdvisorItems(data, pluginXid) {
	var items = (data && data.items) || [];
	$('content_state').innerText = data && data.status === 'ok' ? '预检通过' : '预检发现 ' + ((data && data.errorCount) || items.length) + ' 个问题';
	$('content_revisions').innerHTML = items.length ? items.map(function(item) {
		return esc(item.level || 'info') + ': ' + esc(item.message || '');
	}).join('<br>') : $('content_revisions').innerHTML;
	renderAcceptancePaths(items, pluginXid);
}

function runPreflightForSpec(spec) {
	var pluginXid = spec.generatedPluginXid || spec.xid || '';
	updateImpact();
	return ContentApi.preflight(spec).then(function(ret) {
		if (!ret || !ret.result) {
			$('content_state').innerText = ret && ret.message ? ret.message : '预检失败';
			return {ok:false, message:ret && ret.message ? ret.message : '预检失败', data:null};
		}
		var data = ret && ret.data ? ret.data : {};
		renderAdvisorItems(data, pluginXid);
		contentState.preview = {spec:spec, result:data};
		renderMigration(contentState.preview);
		return {ok:data.status === 'ok', message:'', data:data};
	});
}

function editorSnapshot() {
	if (!$('advanced_spec').readOnly) { alert('请先应用或放弃 JSON 修改'); return null; }
	var fields = commitFieldForm();
	if (!fields.ok) { alert(fields.message); return null; }
	var spec = buildSpec();
	if (!spec.xid || !spec.title) { alert('请填写模型标识和标题'); return null; }
	return {spec: JSON.parse(JSON.stringify(spec)), revision: spec.xid === contentState.xid ? contentState.revision || 0 : 0};
}

async function saveSnapshot(snapshot) {
	var spec = snapshot.spec;
	var draftToken = draftVersion;
	var ret = await ContentApi.saveModel(spec, snapshot.revision);
	if (!ret || !ret.result) { alert(ret && ret.message || '保存失败'); return null; }
	var data = ret.data;
	clearDraft();
	contentState.xid = data.xid;
	if (draftToken !== draftVersion) markDraft();
	contentState.revision = data.revision;
	$('content_title').innerText = spec.title;
	$('content_meta').innerText = '修订 ' + data.revision + ' / 已应用 ' + data.appliedRevision;
	$('content_state').innerText = '已保存修订 ' + data.revision;
	history.replaceState(null, '', '/admin/view/content/editor?xid=' + encodeURIComponent(data.xid));
	loadRevisions(data.xid);
	loadGenerations(data.xid);
	return data;
}

function saveModel() {
	var snapshot = editorSnapshot();
	if (snapshot) return saveSnapshot(snapshot);
}

function preflight() {
	var snapshot = editorSnapshot();
	if (snapshot) return runPreflightForSpec(snapshot.spec);
}

async function generatePlugin() {
	var snapshot = editorSnapshot();
	if (!snapshot) return;
	var buttons = ['content_save','content_preflight','content_generate'].map($);
	buttons.forEach(function(b) { b.disabled = true; });
	try {
		var check = await runPreflightForSpec(snapshot.spec);
		if (!check.ok) { alert(check.message || '预检未通过，已停止生成'); return; }
		var warnings = check.data.items.filter(function(item) { return item.level === 'warning'; });
		if (warnings.length && !confirm('预检包含 ' + warnings.length + ' 条风险提示，确认保存并生成？')) return;
		var saved = await saveSnapshot(snapshot);
		if (!saved) return;
		var ret = await ContentApi.generate(saved.xid, saved.revision);
		if (!ret.result) { alert(ret.message || '生成失败'); return; }
		$('content_state').innerText = '已生成候选插件 ' + ret.data.pluginXid + '，修订 ' + ret.data.revision + '。启用或重载后生效';
		loadGenerations(saved.xid);
	} finally {
		buttons.forEach(function(b) { b.disabled = false; });
	}
}
