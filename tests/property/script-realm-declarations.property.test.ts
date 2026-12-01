import {expect,test} from 'bun:test';
import ts from 'typescript';
import vm from 'node:vm';
import {mkdtemp,writeFile,rm} from 'node:fs/promises';
import {tmpdir} from 'node:os';
import {join} from 'node:path';
import {sourceEvaluationInvocations} from '../../src/source-value-flow';

/* GlobalDeclarationInstantiation (ES2026 16.1.7) per Realm: a Script that
 * $262.evalScript or a created Realm's evalScript runs declares its
 * top-level var and function names as that Realm's global object
 * properties and its let, const and class names as that Realm's global
 * lexical bindings, which a later Script in the same Realm resolves.
 *
 * The analysis runs as the compiler drives it: main.js is the only root,
 * each finite evalScript source becomes a generated Script entry of kind
 * "script", and the solve repeats until no new source appears. Every
 * declaration form is generated in the current Realm and in a created one;
 * a second Script reads the name back as its completion value, which the
 * program passes to eval. The oracle runs the same program with a node:vm
 * context per Realm: its output must be one of the eval's finite choices. */

async function finalChoices(body:string):Promise<readonly string[]|null>{
 const directory=await mkdtemp(join(tmpdir(),'tsc2c-script-realm-'));
 try{
  const main=join(directory,'main.js');await writeFile(main,body);
  const roots=[main],evaluations:{source:string;entry:string;kind:'script'}[]=[],known=new Set<string>();
  for(let round=0;round<8;round++){
   const result=sourceEvaluationInvocations(ts.createProgram(roots,{allowJs:true,noLib:true}),{roots:[main],host:'test262',evaluations});
   let added=false;
   for(const invocation of result){
    if(invocation.operation!=='eval-script'||!invocation.choices)continue;
    for(const source of invocation.choices){
     if(known.has(source))continue;known.add(source);
     const entry=join(directory,`script-${known.size}.js`);await writeFile(entry,source);
     roots.push(entry);evaluations.push({source,entry,kind:'script'});added=true;
    }
   }
   if(!added)return result.find(invocation=>invocation.operation==='eval'&&invocation.node.getSourceFile().fileName===main)?.choices??null;
  }
  throw new Error('evalScript sources did not converge');
 }finally{await rm(directory,{recursive:true,force:true});}
}

function oracle(body:string):string{
 const printed:string[]=[];
 const realm=()=>{const context=vm.createContext({});return {global:vm.runInContext('globalThis',context),evalScript:(source:string)=>vm.runInContext(source,context)};};
 const main=vm.createContext({print:(text:string)=>printed.push(String(text))});
 main.$262={createRealm:realm,evalScript:(source:string)=>vm.runInContext(source,main),global:vm.runInContext('globalThis',main)};
 vm.runInContext(body,main);
 return printed[0]!;
}

const declarations=['var d = 1;','let d = 1;','const d = 1;','function d() { return 1; }','class d {}'] as const;
const realms=[{name:'current',setup:'var host = $262;'},{name:'created',setup:'var host = $262.createRealm();'}] as const;

test('a Script declaration is a binding of the Realm that runs it',async()=>{
 for(const declaration of declarations)for(const realm of realms){
  const body=`${realm.setup}
host.evalScript(${JSON.stringify(declaration)});
var observed = host.evalScript("typeof d");
eval("print('" + observed + "')");
`;
  const expected=`print('${oracle(body)}')`;
  const result=await finalChoices(body);
  expect({declaration,realm:realm.name,admitted:result!==null&&result.includes(expected)}).toEqual({declaration,realm:realm.name,admitted:true});
 }
},600_000);
