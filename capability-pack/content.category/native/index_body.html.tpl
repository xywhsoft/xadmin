{{#if:categoryNav}}
<nav class="category-nav" aria-label="栏目">
  <a href="?">全部</a>
  {{#foreach:categoryNav}}<a href="?categoryId={{$id}}">{{$title}}</a>{{#end}}
</nav>
{{#end}}
{{#if:category}}
<section aria-label="当前栏目">
  <h2>{{$category.title}}</h2>
  {{#if:category.description}}<p>{{$category.description}}</p>{{#end}}
</section>
{{#end}}
