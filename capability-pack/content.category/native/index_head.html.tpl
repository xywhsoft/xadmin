{{#if:categoryKeywords}}<meta name="keywords" content="{{$categoryKeywords}}">{{#end}}
{{#if:categoryDescription}}<meta name="description" content="{{$categoryDescription}}">{{#end}}
{{#if:categoryCanonical}}<link rel="canonical" href="{{$categoryCanonical}}">{{#end}}
<style>
.category-nav { display: flex; flex-wrap: wrap; gap: .75rem; margin-block: 1rem; }
.category-content.compact { line-height: 1.2; }
.category-content.grid { display: grid; grid-template-columns: repeat(auto-fit, minmax(12rem, 1fr)); gap: .75rem; padding: 0; list-style: none; }
.category-content.grid li { border: 1px solid #ddd; padding: .75rem; }
.category-content.feature li:first-child { font-size: 1.35rem; font-weight: 600; }
</style>
