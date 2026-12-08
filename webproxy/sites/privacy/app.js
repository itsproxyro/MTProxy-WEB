(() => {
  'use strict';
  const $ = selector => document.querySelector(selector);
  const $$ = selector => [...document.querySelectorAll(selector)];
  const R = window.PrivacyRender;
  const cfg = window.SITE_CONFIG || {};
  const params = new URLSearchParams(location.search);
  const readPref = key => {try{return localStorage.getItem(key);}catch(_){return null;}};
  const savePref = (key,value) => {try{localStorage.setItem(key,value);}catch(_){}};
  let lang='fa',requestType='delete',hits=[],activeHit=-1,searchTimer,lastQuery='',rafPending=false;
  const ui=()=>window.POLICY[lang].ui;
  const digits=n=>R.number(n,lang).replace(/^0(?=\d)/,'');
  const reduceMotion=()=>matchMedia('(prefers-reduced-motion: reduce)').matches;
  function updateTemplate(){
    $('#request-template').value=ui().templates[requestType];
    $$('.type-button').forEach(b=>b.setAttribute('aria-pressed',String(b.dataset.requestType===requestType)));
    $('#copy-status').textContent='';
  }
  function clearMarks(){
    $$('#policy-sections mark.search-hit').forEach(mark=>mark.replaceWith(document.createTextNode(mark.textContent)));
    $('#policy-sections').normalize();hits=[];activeHit=-1;
  }
  // Map normalized characters back to the original text so Persian variants
  // and half-spaces can be searched without corrupting the displayed words.
  function normalized(raw){
    let text='',offsets=[];
    for(let i=0;i<raw.length;i++){
      let c=raw[i].toLowerCase().replace(/[يى]/,'ی').replace(/ك/,'ک');
      if(/[\u064b-\u065f\u0670]/.test(c))continue;
      if(/[\s\u200c\u200d]/.test(c))c=' ';
      if(c===' '&&text.endsWith(' '))continue;
      text+=c;offsets.push(i);
    }
    return {text,offsets};
  }
  function refreshSearch(){
    clearMarks();
    const query=normalized($('#policy-search').value).text.trim();lastQuery=query;
    $('#clear-search').hidden=!query;$('#search-controls').hidden=!query;
    if(query){
      const walker=document.createTreeWalker($('#policy-sections'),NodeFilter.SHOW_TEXT,{
        acceptNode: node=>node.parentElement.closest('h3,p,li,dt,dd')?NodeFilter.FILTER_ACCEPT:NodeFilter.FILTER_REJECT
      });
      const searchable=[];
      while(walker.nextNode())searchable.push(walker.currentNode);
      searchable.forEach(node=>{
        const raw=node.textContent,n=normalized(raw);let from=0,at=0,cursor=0;
        const fragment=document.createDocumentFragment();
        while((at=n.text.indexOf(query,from))!==-1){
          const start=n.offsets[at],end=n.offsets[at+query.length-1]+1;
          fragment.append(document.createTextNode(raw.slice(cursor,start)));
          const mark=document.createElement('mark');mark.className='search-hit';mark.textContent=raw.slice(start,end);fragment.append(mark);hits.push(mark);
          cursor=end;from=at+query.length;
        }
        if(cursor){fragment.append(document.createTextNode(raw.slice(cursor)));node.replaceWith(fragment);}
      });
    }
    $('#previous-result').disabled=!hits.length;$('#next-result').disabled=!hits.length;
    updateSearchCounter();
  }
  function updateSearchCounter(){
    $('#search-counter').textContent=hits.length?`${digits(activeHit<0?0:activeHit+1)} ${ui().resultsOf} ${digits(hits.length)}`:ui().noResults;
  }
  function goToHit(step){
    if(normalized($('#policy-search').value).text.trim()!==lastQuery){clearTimeout(searchTimer);refreshSearch();}
    if(!hits.length)return;
    hits[activeHit]?.classList.remove('current');
    activeHit=activeHit<0?(step<0?hits.length-1:0):(activeHit+step+hits.length)%hits.length;
    hits[activeHit].classList.add('current');
    hits[activeHit].scrollIntoView({block:'center',behavior:reduceMotion()?'instant':'smooth'});
    updateSearchCounter();
  }
  function setLanguage(value){
    if(value!=='fa'&&value!=='en')value='fa';
    const p=window.POLICY[value];lang=value;
    p.ui.brand=(value==='fa'?cfg.brandFa:cfg.brandEn)||p.ui.brand;
    document.documentElement.lang=value;document.documentElement.dir=p.dir;document.title=p.title;
    $$('[data-i18n]').forEach(el=>{const text=p.ui[el.dataset.i18n];if(typeof text==='string')el.textContent=text;});
    $$('[data-i18n-html]').forEach(el=>{el.innerHTML=p.ui[el.dataset.i18nHtml];});
    $$('[data-label]').forEach(el=>el.setAttribute('aria-label',p.ui[el.dataset.label]));
    $$('[data-language]').forEach(el=>el.setAttribute('aria-pressed',String(el.dataset.language===value)));
    $$('[data-digit]').forEach(el=>{el.textContent=digits(Number(el.dataset.digit));});
    $('#policy-sections').innerHTML=R.sections(p);$('#toc').innerHTML=R.toc(p);$('#faq-items').innerHTML=R.faq(p);
    $('#policy-search').placeholder=p.ui.search;$('#policy-search').value='';
    $('#download-policy').href=`./privacy-${value}.txt`;
    const words=R.text(p).split(/\s+/).length;
    $('#reading-time').textContent=`${digits(Math.ceil(words/190))} ${p.ui.readingMinutes}`;
    clearTimeout(searchTimer);refreshSearch();updateTemplate();updateScroll();savePref('privacy-language',value);
  }
  function setTheme(value){
    document.documentElement.dataset.theme=value;$('#theme-toggle').innerHTML=R.icon(value==='dark'?'sun':'moon');
    document.querySelector('meta[name="theme-color"]').content=value==='dark'?'#101c18':'#f1f5f3';savePref('privacy-theme',value);
  }
  function setLarge(value){document.body.classList.toggle('large-text',value);$('#text-size').setAttribute('aria-pressed',String(value));savePref('privacy-large',String(value));}
  function updateScroll(){
    const box=$('#policy').getBoundingClientRect();const start=scrollY+box.top-120;
    const length=Math.max(1,box.height-innerHeight+120);const progress=Math.min(100,Math.max(0,(scrollY-start)/length*100));
    $('#header-progress').style.width=`${progress}%`;$('#reading-track').style.width=`${progress}%`;$('#progress-text').textContent=`${digits(Math.round(progress))}${lang==='fa'?'٪':'%'}`;
    let id=window.POLICY[lang].sections[0].id;
    $$('.policy-section').forEach(el=>{if(el.getBoundingClientRect().top<260)id=el.id;});
    $$('#toc a').forEach(a=>{const active=a.hash===`#${id}`;a.classList.toggle('active',active);if(active)a.setAttribute('aria-current','location');else a.removeAttribute('aria-current');});
    $('#back-top').classList.toggle('visible',scrollY>700);
  }
  const bot=(cfg.botUsername||params.get('bot')||'').replace(/^@/,'');
  if(/^[A-Za-z][A-Za-z0-9_]{4,31}$/.test(bot))$$('[data-bot-link]').forEach(a=>{a.href=`https://t.me/${bot}`;a.hidden=false;});
  document.addEventListener('click',event=>{
    const language=event.target.closest('[data-language]');if(language)setLanguage(language.dataset.language);
    if(event.target.closest('[data-request]')){updateTemplate();$('#request-dialog').showModal();document.body.classList.add('dialog-open');}
    const type=event.target.closest('[data-request-type]');if(type){requestType=type.dataset.requestType;updateTemplate();}
    if(event.target.closest('#toc a')&&matchMedia('(max-width:900px)').matches)$('#toc-panel').open=false;
  });
  $('#close-dialog').addEventListener('click',()=>$('#request-dialog').close());
  $('#request-dialog').addEventListener('close',()=>{document.body.classList.remove('dialog-open');$('#request-template').value='';$('#copy-status').textContent='';});
  $('#request-dialog').addEventListener('click',event=>{if(event.target!==event.currentTarget)return;const b=event.currentTarget.getBoundingClientRect();if(event.clientX<b.left||event.clientX>b.right||event.clientY<b.top||event.clientY>b.bottom)event.currentTarget.close();});
  $('#copy-request').addEventListener('click',async()=>{
    const field=$('#request-template');let copied=false;
    if(navigator.clipboard&&window.isSecureContext){try{await navigator.clipboard.writeText(field.value);copied=true;}catch(_){}}
    if(!copied){field.focus();field.select();try{copied=document.execCommand('copy');}catch(_){}}
    $('#copy-status').textContent=copied?ui().copied:ui().copyFallback;
  });
  $('#theme-toggle').addEventListener('click',()=>setTheme(document.documentElement.dataset.theme==='dark'?'light':'dark'));
  $('#text-size').addEventListener('click',()=>setLarge(!document.body.classList.contains('large-text')));
  $('#policy-search').addEventListener('input',()=>{clearTimeout(searchTimer);searchTimer=setTimeout(refreshSearch,160);});
  $('#policy-search').addEventListener('keydown',event=>{if(event.key==='Enter'){event.preventDefault();clearTimeout(searchTimer);goToHit(event.shiftKey?-1:1);}if(event.key==='Escape'){$('#policy-search').value='';refreshSearch();}});
  $('#clear-search').addEventListener('click',()=>{clearTimeout(searchTimer);$('#policy-search').value='';refreshSearch();$('#policy-search').focus();});
  $('#previous-result').addEventListener('click',()=>goToHit(-1));$('#next-result').addEventListener('click',()=>goToHit(1));
  document.addEventListener('keydown',event=>{if((event.ctrlKey||event.metaKey)&&event.key.toLowerCase()==='k'&&!$('#request-dialog').open){event.preventDefault();$('#policy-search').focus();}});
  $('#print-button').addEventListener('click',()=>window.print());
  let printStates=[];window.addEventListener('beforeprint',()=>{printStates=$$('#faq-items details').map(d=>d.open);$$('#faq-items details').forEach(d=>{d.open=true;});});window.addEventListener('afterprint',()=>{$$('#faq-items details').forEach((d,i)=>{d.open=!!printStates[i];});});
  const compact=matchMedia('(max-width:900px)');$('#toc-panel').open=!compact.matches;compact.addEventListener('change',event=>{$('#toc-panel').open=!event.matches;});
  window.addEventListener('scroll',()=>{if(!rafPending){rafPending=true;requestAnimationFrame(()=>{updateScroll();rafPending=false;});}},{passive:true});window.addEventListener('resize',updateScroll);
  setTheme(readPref('privacy-theme')==='dark'?'dark':'light');setLarge(readPref('privacy-large')==='true');
  setLanguage(params.get('lang')||readPref('privacy-language')||cfg.defaultLanguage||'fa');
})();
