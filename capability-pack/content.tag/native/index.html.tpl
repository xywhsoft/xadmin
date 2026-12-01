<label>标签 <select form="content-search" name="tagId">
  <option value="0">全部</option>
  {{#foreach:tagOptions}}<option value="{{$id}}"{{#if:selected}} selected{{#end}}>{{$label}}</option>{{#end}}
</select></label>
{{#if:tagId}}<input form="content-pagination" type="hidden" name="tagId" value="{{$tagId}}">{{#end}}
