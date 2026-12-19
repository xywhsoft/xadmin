<datalist id="content-suggestions"></datalist>
<script>
document.addEventListener('DOMContentLoaded', () => {
  const input = document.querySelector('main input[name="q"]');
  const items = document.getElementById('content-suggestions');
  if (!input || !location.pathname.startsWith('/plugin/')) return;
  input.setAttribute('list', items.id);
  let timer, request;
  input.addEventListener('input', () => {
    clearTimeout(timer);
    request?.abort();
    items.replaceChildren();
    if (!input.value.trim()) return;
    timer = setTimeout(async () => {
      request = new AbortController();
      const params = new URLSearchParams({q:input.value, limit:6});
      const category = new URLSearchParams(location.search).get('categoryId');
      if (category) params.set('categoryId', category);
      try {
        const url = '/api' + location.pathname.replace(/\/$/, '') + '/search/suggest?' + params;
        const result = await (await fetch(url, {signal:request.signal, cache:'no-store'})).json();
        if (result.result && input.value === params.get('q')) {
          items.replaceChildren(...result.data.map(item => new Option(item.title, item.title)));
        }
      } catch { /* Regular search remains available. */ }
    }, 220);
  });
});
</script>
