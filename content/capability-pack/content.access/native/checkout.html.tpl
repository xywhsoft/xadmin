<!doctype html>
<html lang="zh-CN">
<head>
<meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>付费阅读</title>
<style>
body{font:16px/1.7 system-ui;color:#16342f;background:#f2f6f5;margin:0}
main{max-width:30rem;margin:10vh auto;padding:2rem;background:white;border-radius:1rem}
h1{font-size:1.5rem}a{color:#176252}button{font:inherit;background:#176252;color:white;padding:.6rem 1.4rem;border:0;border-radius:.5rem;cursor:pointer}
button:disabled{opacity:.55}nav{margin-top:2rem}
</style>
</head>
<body><main>
<h1>付费阅读</h1><p id="item"></p><p id="message" role="status">正在查询阅读权限…</p>
<button id="purchase" type="button" hidden>确认购买</button>
<a id="read" hidden>阅读内容</a>
<nav><a href="/account" target="_blank" rel="noopener">登录会员</a> · <a href="/account/billing">查看余额和账单</a></nav>
<details id="orders"><summary>我的购阅记录</summary>
<div id="receipts" aria-live="polite"></div><button type="button" id="more" hidden>加载更多</button></details>
</main>
<script>
(async () => {
  let orderPage = 0;
  const orders = document.getElementById('orders'), rows = document.getElementById('receipts'), more = document.getElementById('more');
  async function loadOrders() {
    more.disabled = true;
    try {
      const result = await (await fetch('orders?page=' + (orderPage + 1), {cache:'no-store'})).json();
      if (!result.result) throw Error();
      if (!orderPage) rows.replaceChildren();
      for (const item of result.data) {
        const p = document.createElement('p');
        p.textContent = new Date(item.purchasedAt * 1000).toLocaleString() + ' · 内容 ' + item.asset +
          ' · ¥' + (item.chargedMicros / 1000000).toFixed(2) + (item.state === 'refunded' ? ' 已退款' : ' 已支付') +
          ' · 订单 ' + item.requestId;
        if (item.state === 'settled') {
          const link = document.createElement('a');
          link.textContent = ' 阅读';
          link.href = '/plugin/{{PLUGIN_XID}}/detail?id=' + encodeURIComponent(item.asset);
          p.append(link);
        }
        rows.append(p);
      }
      if (!orderPage && !result.data.length) rows.textContent = '暂无订单';
      more.hidden = result.data.length < 20;
      orderPage++;
    } catch { rows.textContent = '请登录后重新查询'; orderPage = 0; }
    finally { more.disabled = false; }
  }
  orders.ontoggle = () => { if (orders.open) { orderPage = 0; loadOrders(); } };
  more.onclick = loadOrders;
  const contentId = Number(new URLSearchParams(location.search).get('contentId'));
  const message = document.getElementById('message'), buy = document.getElementById('purchase');
  const read = document.getElementById('read');
  if (!Number.isSafeInteger(contentId) || contentId < 1) { message.textContent = '内容编号无效'; return; }
  document.getElementById('item').textContent = '{{PLUGIN_XID}} · 内容编号 ' + contentId;
  function granted() {
    buy.hidden = true;
    message.textContent = '已获得阅读权限';
    read.href = '/plugin/{{PLUGIN_XID}}/detail?id=' + contentId;
    read.hidden = false;
    if (orders.open) { orderPage = 0; loadOrders(); }
  }
  let price;
  try {
    const {data} = await (await fetch('check?contentId=' + contentId, {cache: 'no-store'})).json();
    if (data.allowed) return granted();
    if (!data.payRequired || data.price < 1) { message.textContent = '当前内容不可购买'; return; }
    price = data.price;
  } catch { message.textContent = '读取失败，请刷新重试'; return; }
  const operationId = Array.from(crypto.getRandomValues(new Uint32Array(4))).join('.');
  message.textContent = '一次购买，使用会员现金余额支付。';
  buy.textContent = '确认支付 ¥' + (price / 100).toFixed(2);
  buy.hidden = false;
  buy.onclick = async () => {
    buy.disabled = true;
    try {
      const csrf = document.cookie.split(';').map(s => s.trim()).find(s => s.startsWith('MCSRF='))?.slice(6);
      const response = await fetch('purchase', {method:'POST', headers:{'Content-Type':'application/json','X-CSRF-Token':csrf || ''},
        body: JSON.stringify({contentId, price, operationId})});
      if (response.ok && (await response.json()).allowed) return granted();
      message.textContent = ({401:'请先登录会员', 402:'账户余额不足', 403:'请重新登录并刷新页面', 409:'订单或价格已变化，请刷新确认',
        404:'内容未发布', 503:'计费服务暂不可用'})[response.status] || '购买失败，请重试';
    } catch { message.textContent = '未收到确认，请重试以查询原订单'; }
    finally { buy.disabled = false; }
  };
})();
</script></body></html>
