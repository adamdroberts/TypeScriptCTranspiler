import {expect,test} from 'bun:test';
import {SourceFacts} from '../../src/source-value-flow';

/* A cell's value set is its own atoms plus what its copy edges reach: a value
 * edge carries every value of its source, an origin edge only the source's
 * unknown atoms (transitively over every edge). Collections keep their
 * reachable lists and, when the graph grows, merge only what became
 * reachable (strongly connected components share one union; a pure
 * forwarder shares its source's list).
 *
 * Random interleavings of atom additions, value and origin edges (cycles and
 * self-edges included) and queries are checked against a from-scratch
 * reachability reference after every step, and growth at the head of a long
 * copy chain read at every cell stays linear in the chain per round. */

type Atom={tag:string;id:number};
function rng(seed:number):()=>number {let s=seed>>>0||1;return ()=>{s^=s<<13;s>>>=0;s^=s>>>17;s^=s<<5;s>>>=0;return s/4294967296;};}

function reference(nodes:readonly {own:Atom[];edges:Map<number,'value'|'origin'>}[],start:number):Set<Atom> {
 const result=new Set<Atom>(),seen=new Set<string>(),stack:[number,boolean][]=[[start,false]];
 while(stack.length){
  const [index,origins]=stack.pop()!,key=index+':'+origins;if(seen.has(key))continue;seen.add(key);
  for(const atom of nodes[index]!.own)if(!origins||atom.tag==='unknown')result.add(atom);
  for(const [source,kind] of nodes[index]!.edges)stack.push([source,origins||kind==='origin']);
 }
 return result;
}

test('random growth of a copy graph keeps every reachable list exact',()=>{
 for(let seed=1;seed<=300;seed++){
  const random=rng(seed),count=2+Math.floor(random()*12);
  const facts=Array.from({length:count},()=>new SourceFacts());
  const model=Array.from({length:count},()=>({own:[] as Atom[],edges:new Map<number,'value'|'origin'>()}));
  let next=0;
  for(let step=0;step<80;step++){
   const choice=random(),target=Math.floor(random()*count);
   if(choice<0.35){
    const atom:Atom={tag:random()<0.3?'unknown':'primitive',id:next++};
    facts[target]!.add(atom as never);model[target]!.own.push(atom);
   } else if(choice<0.65){
    const source=Math.floor(random()*count),kind=random()<0.7?'value':'origin';
    // A value edge is never weakened to origin (reach only grows).
    facts[target]!.addSource(facts[source]!,kind);if(model[target]!.edges.get(source)!=='value')model[target]!.edges.set(source,kind);
   } else {
    const expected=reference(model,target),actual=[...facts[target]!] as unknown as Atom[];
    expect({seed,step,size:actual.length,unique:new Set(actual).size}).toEqual({seed,step,size:expected.size,unique:expected.size});
    for(const atom of actual)expect({seed,step,reachable:expected.has(atom)}).toEqual({seed,step,reachable:true});
    expect(facts[target]!.size).toBe(expected.size);
    const probe=model[Math.floor(random()*count)]!.own[0];
    if(probe)expect({seed,step,has:facts[target]!.has(probe as never)}).toEqual({seed,step,has:expected.has(probe)});
   }
  }
  for(let index=0;index<count;index++)expect(new Set([...facts[index]!] as unknown as Atom[])).toEqual(reference(model,index));
 }
});

test('growth at the head of a 20000-cell copy chain read at every cell stays linear per round',()=>{
 const length=20_000,chain=Array.from({length},()=>new SourceFacts()),initial=5000;
 for(let id=0;id<initial;id++)chain[0]!.add({tag:'primitive',id:-1-id} as never);
 for(let index=1;index<length;index++)chain[index]!.addSource(chain[index-1]!,'value');
 // A cycle in the middle and an origin branch keep it from being a plain list.
 chain[length/2]!.addSource(chain[length/2+10]!,'value');
 const branch=new SourceFacts();branch.addSource(chain[length/4]!,'origin');chain[length-1]!.addSource(branch,'value');
 const started=performance.now();
 for(let round=0;round<50;round++){
  chain[0]!.add({tag:round%10===0?'unknown':'primitive',id:round} as never);
  for(let index=0;index<length;index++)if(chain[index]!.size!==initial+round+1)throw new Error(`round ${round} cell ${index}: ${chain[index]!.size}`);
 }
 // Copying each predecessor's 5000-value list per read is cells × values
 // per round (minutes here); merging only new values is linear in cells.
 expect(performance.now()-started).toBeLessThan(30_000);
},300_000);

test('a 20000-collection chain read only at its root keeps one list, not one per collection',()=>{
 // Each collection has its own atom and one reader; only the root is
 // queried, so the members merge inline into the root's list.
 const length=20_000,chain=Array.from({length},(_,index)=>new SourceFacts().add({tag:'primitive',id:index} as never));
 for(let index=1;index<length;index++)chain[index]!.addSource(chain[index-1]!,'value');
 const root=chain[length-1]!,memory=process.memoryUsage().rss,started=performance.now();
 for(let round=0;round<50;round++){
  chain[Math.floor(round*length/50)]!.add({tag:'primitive',id:length+round} as never);
  if(root.size!==length+round+1)throw new Error(`round ${round}: ${root.size}`);
 }
 // A store per member holds length²/2 atoms: 21 s and 25 GB here before,
 // 0.4 s and under 0.3 GB with one list.
 expect(performance.now()-started).toBeLessThan(8_000);
 expect(process.memoryUsage().rss-memory).toBeLessThan(4*2**30);
 // A member queried later gets its own complete list.
 expect(chain[length/2]!.size).toBe(length/2+1+26);
},300_000);
