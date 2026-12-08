import {fileURLToPath} from 'node:url';
process.chdir(fileURLToPath(new URL('../',import.meta.url)));
import fs from 'node:fs';
import vm from 'node:vm';
const context={window:{}};vm.createContext(context);
for(const file of ['config.js','content.js','render.js'])vm.runInContext(fs.readFileSync(''+file,'utf8'),context);
const {POLICY,PrivacyRender:r,SITE_CONFIG:cfg}=context.window;
for(const lang of ['fa','en']){
  POLICY[lang].ui.brand=(lang==='fa'?cfg.brandFa:cfg.brandEn)||POLICY[lang].ui.brand;
  fs.writeFileSync(`privacy-${lang}.txt`,r.text(POLICY[lang]));
}
const p=POLICY.fa;
const icons=fs.readFileSync('icons.svg','utf8').replace('<svg xmlns=','<svg class="svg-defs" aria-hidden="true" xmlns=');
const html=fs.readFileSync('source/index.template.html','utf8').replace(/\{\{([^}]+)\}\}/g,(_,key)=>{
  if(key==='title')return p.title;if(key==='icons')return icons;
  if(key==='sections')return r.sections(p);if(key==='toc')return r.toc(p);if(key==='faq')return r.faq(p);
  if(key==='readingTime')return r.number(Math.ceil(r.text(p).split(/\s+/).length/190),'fa')+' '+p.ui.readingMinutes;
  if(key.startsWith('icon:'))return r.icon(key.slice(5),key==='icon:arrow'?'directional':'');
  if(typeof p.ui[key]==='string')return p.ui[key];throw new Error('Unknown template field: '+key);
});
fs.writeFileSync('index.html',html);console.log('Built 10 sections, two languages, and two text exports.');
