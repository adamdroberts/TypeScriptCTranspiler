import ts from 'typescript';
import {classDefinitionPlan} from './emit/class-definition';

type Definition=ts.ClassLikeDeclaration|ts.SwitchStatement|ts.BinaryExpression;
interface Region {readonly definition:Definition;readonly domain:object;readonly index:number;}
/** Source offsets order ordinary siblings within an evaluation region.
 * Class keys precede static initialization; switch selection precedes every
 * body it selects. Assignment regions separate Reference, value and store
 * stages. Deferred class bodies retain their separate activations. */
export class SourceEvaluationOrder {
    private readonly assignments=new WeakMap<ts.BinaryExpression,{structured:boolean}>();
    private readonly completions=new WeakMap<ts.Node,Map<ts.Node,ts.Node>>();
    registerAssignment(operation:ts.BinaryExpression,structured:boolean):void {this.assignments.set(operation,{structured});}
    /** A Reference keeps its raw key until the first GetValue/PutValue.
     * Structured targets retain their local position within the binding tree. */
    referenceCompletion(target:ts.Node,operation:ts.Node):ts.Node {
        let operations=this.completions.get(target);if(!operations){operations=new Map();this.completions.set(target,operations);}
        const cached=operations.get(operation);if(cached)return cached;
        const assignment=ts.isBinaryExpression(operation)?this.assignments.get(operation):undefined;
        const local=!!assignment?.structured,anchor=local?target:operation;
        const point=ts.setTextRange(ts.factory.createEmptyStatement(),{pos:anchor.end,end:anchor.end});
        (point as ts.Node&{parent:ts.Node}).parent=anchor;operations.set(operation,point);
        if(assignment&&!local)this.regions.set(point,{definition:operation as ts.BinaryExpression,domain:operation,index:2});
        return point;
    }
    private readonly indexed=new WeakSet<ts.SourceFile>();
    private readonly regions=new WeakMap<ts.Node,Region>();
    private readonly paths=new WeakMap<ts.Node,readonly (Region|{definition:Definition})[]>();
    private index(source:ts.SourceFile):void {
        if(this.indexed.has(source))return;this.indexed.add(source);
        const pending:ts.Node[]=[source];
        while(pending.length){const node=pending.pop()!;
            if(ts.isClassLike(node)){
                const definition=node,instance={},stages=classDefinitionPlan(definition);let index=0,instanceIndex=0;
                const retain=(root:ts.Node|undefined,domain:object,position:number)=>{if(root)this.regions.set(root,{definition,domain,index:position});};
                for(const stage of stages){
                    if(stage.kind==='heritage')retain(stage.expression,definition,index++);
                    else if(stage.kind==='element'){
                        if(stage.key)retain(stage.key,definition,index++);
                        const member=stage.member;
                        if(ts.isPropertyDeclaration(member)&&!(ts.getModifiers(member)??[]).some(modifier=>modifier.kind===ts.SyntaxKind.StaticKeyword))retain(member.initializer,instance,instanceIndex++);
                    }else if(stage.kind==='complete'){
                        for(const member of definition.members){
                            if(ts.isClassStaticBlockDeclaration(member))retain(member.body,definition,index++);
                            else if(ts.isPropertyDeclaration(member)&&(ts.getModifiers(member)??[]).some(modifier=>modifier.kind===ts.SyntaxKind.StaticKeyword))retain(member.initializer,definition,index++);
                        }
                    }
                }
                for(const member of definition.members)if(ts.isFunctionLike(member)){
                    for(const parameter of member.parameters)retain(parameter,member,0);
                    if('body' in member)retain(member.body,member,0);
                }
            }
            if(ts.isSwitchStatement(node)){
                const definition=node,retain=(root:ts.Node,index:number)=>this.regions.set(root,{definition,domain:definition,index});
                retain(definition.expression,0);
                for(const clause of definition.caseBlock.clauses){
                    if(ts.isCaseClause(clause))retain(clause.expression,1);
                    for(const statement of clause.statements)retain(statement,2);
                }
            }
            if(ts.isBinaryExpression(node)){
                const assignment=this.assignments.get(node);
                if(assignment){
                    this.regions.set(node.left,{definition:node,domain:node,index:assignment.structured?1:0});
                    this.regions.set(node.right,{definition:node,domain:node,index:assignment.structured?0:1});
                }
            }
            ts.forEachChild(node,child=>{pending.push(child);});
        }
    }
    private path(node:ts.Node):readonly (Region|{definition:Definition})[] {
        const prior=this.paths.get(node);if(prior)return prior;
        this.index(this.sourceFile(node));
        const regions=new Map<Definition,Region>(),path:(Region|{definition:Definition})[]=[];
        for(let current:ts.Node|undefined=node;current;current=current.parent){
            const region=this.regions.get(current);if(region&&!regions.has(region.definition))regions.set(region.definition,region);
            if((ts.isClassLike(current)||ts.isSwitchStatement(current)||ts.isBinaryExpression(current)&&this.assignments.has(current))&&current!==node)path.push(regions.get(current)??{definition:current});
        }
        path.reverse();this.paths.set(node,path);return path;
    }
    private readonly sourceFiles=new WeakMap<ts.Node,ts.SourceFile>();
    private sourceFile(node:ts.Node):ts.SourceFile {
        let source=this.sourceFiles.get(node);if(!source){source=node.getSourceFile();this.sourceFiles.set(node,source);}return source;
    }
    // Node starts and the order itself depend only on the syntax trees, which
    // never change, so both are computed once per node and node pair.
    private readonly starts=new WeakMap<ts.Node,number>();
    private start(node:ts.Node,source:ts.SourceFile):number {
        let start=this.starts.get(node);if(start===undefined){start=node.getStart(source);this.starts.set(node,start);}return start;
    }
    private readonly orders=new WeakMap<ts.Node,Map<ts.Node,boolean>>();
    before(left:ts.Node,right:ts.Node):boolean {
        let known=this.orders.get(left);if(!known){known=new Map();this.orders.set(left,known);}
        let order=known.get(right);if(order===undefined){order=this.order(left,right);known.set(right,order);}
        return order;
    }
    private order(left:ts.Node,right:ts.Node):boolean {
        const source=this.sourceFile(left);
        if(left===right||source!==this.sourceFile(right))return false;
        const before=this.path(left),after=this.path(right);
        for(let index=0;index<Math.min(before.length,after.length);index++){
            const a=before[index]!,b=after[index]!;
            if(a.definition!==b.definition)break;
            if(!('domain' in a)||!('domain' in b)||a.domain!==b.domain)return false;
            if(a.index!==b.index)return a.index<b.index;
        }
        const end=left.getEnd(),start=this.start(right,source);
        // Coincident completion points carry no order unless their region
        // stages establish one. In particular, before is irreflexive.
        return end<start||end===start&&(this.start(left,source)!==end||right.getEnd()!==start);
    }
}
