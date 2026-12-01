<!doctype html>
<html lang="zh-CN">
<head>
<meta charset="utf-8"><meta name="viewport" content="width=device-width, initial-scale=1">
<title>{{$documentTitle}}</title>
{{PACK_INDEX_HEAD}}
</head>
<body><main>
<h1>{{$title}}</h1>
{{PACK_INDEX_BODY}}
<form method="get" id="content-search">
  {{#if:categoryId}}<input type="hidden" name="categoryId" value="{{$categoryId}}">{{#end}}
  <label>搜索 <input name="q" value="{{$query}}"></label> <button>搜索</button>
</form>
<ul class="{{$listClass}}">{{#foreach:data}}<li><a href="{{CONTENT_DETAIL_PATH}}?id={{$id}}">{{$title}}</a></li>{{#end}}</ul>
<form method="get" id="content-pagination">
  {{#if:categoryId}}<input type="hidden" name="categoryId" value="{{$categoryId}}">{{#end}}
  <input type="hidden" name="q" value="{{$query}}">
  <input type="hidden" name="limit" value="{{$pageSize}}">
  {{#if:previousPage}}<button name="page" value="{{$previousPage}}">上一页</button>{{#end}}
  {{#if:nextPage}}<button name="page" value="{{$nextPage}}">下一页</button>{{#end}}
</form>
</main></body>
</html>
