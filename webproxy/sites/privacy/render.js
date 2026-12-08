window.PrivacyRender = (() => {
  const escape = value => String(value).replace(/[&<>"']/g, c => ({'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;',"'":'&#39;'}[c]));
  const icon = (name, extra='') => `<svg class="icon ${extra}" aria-hidden="true"><use href="#${name}"></use></svg>`;
  const number = (n,lang) => lang==='fa'?String(n).replace(/\d/g,d=>'۰۱۲۳۴۵۶۷۸۹'[d]):String(n).padStart(2,'0');
  return {
    escape,icon,number,
    sections: p => p.sections.map((s,i)=>`<section class="policy-section" id="${s.id}" aria-labelledby="title-${s.id}"><div class="section-heading"><span class="section-number" aria-hidden="true">${number(i+1,p.lang)}</span><h3 id="title-${s.id}">${escape(s.title)}</h3></div>${s.intro?`<p>${escape(s.intro)}</p>`:''}${(s.paragraphs||[]).map(text=>`<p>${escape(text)}</p>`).join('')}${s.items?`<ul class="data-list">${s.items.map(([title,text])=>`<li><strong>${escape(title)}</strong><p>${escape(text)}</p></li>`).join('')}</ul>`:''}${s.note?`<div class="policy-note">${icon('document')}<p>${escape(s.note)}</p></div>`:''}${s.action?`<button type="button" class="text-button js-only" data-request>${escape(p.ui.supportButton)}${icon('arrow','directional')}</button>`:''}</section>`).join(''),
    toc: p => p.sections.map((s,i)=>`<a href="#${s.id}"><span>${number(i+1,p.lang)}</span><span>${escape(s.short)}</span></a>`).join(''),
    faq: p => p.faqs.map(([question,answer])=>`<details class="faq-item"><summary>${escape(question)}<span class="faq-plus" aria-hidden="true">+</span></summary><p>${escape(answer)}</p></details>`).join(''),
    text: p => `${p.ui.brand}\n${p.ui.policyTitle}\n${p.ui.version} — ${p.ui.date}\n\n${p.ui.policyIntro}\n\n`+p.sections.map((s,i)=>`${i+1}. ${s.title}\n${s.intro?s.intro+'\n\n':''}${(s.paragraphs||[]).join('\n\n')}${(s.items||[]).map(([t,b])=>'\n\n'+t+'\n'+b).join('')}${s.note?'\n\n'+s.note:''}`).join('\n\n')+`\n\n${p.ui.faqTitle}\n\n`+p.faqs.map(([q,a])=>q+'\n'+a).join('\n\n')+'\n'
  };
})();
