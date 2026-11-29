import ts from "typescript";

export type ClassDefinitionStage =
    | { readonly kind: "begin"; readonly definition: ts.ClassLikeDeclaration }
    | { readonly kind: "heritage"; readonly expression: ts.Expression }
    | { readonly kind: "element"; readonly member: ts.ClassElement; readonly key: ts.Expression | null }
    | { readonly kind: "complete"; readonly definition: ts.ClassLikeDeclaration };

/** A static member named "constructor" is an ordinary static method; the
 * source parse shadows its name, so it never arrives as a ConstructorDeclaration. */
export function isClassConstructor(member: ts.Node): member is ts.ConstructorDeclaration {
    return ts.isConstructorDeclaration(member);
}
/** The class's constructor: with overload signatures, the implementation
 * (the declaration with a body). */
export function classConstructorMember(definition: ts.ClassLikeDeclaration): ts.ConstructorDeclaration | undefined {
    return definition.members.find((member): member is ts.ConstructorDeclaration => isClassConstructor(member) && !!member.body) ??
        definition.members.find(isClassConstructor);
}

/** A `declare` field is a TypeScript type annotation only: it defines no
 * field (TypeScript emits nothing for it). */
export function isDeclareField(member: ts.ClassElement): boolean {
    return ts.isPropertyDeclaration(member) &&
        (ts.getModifiers(member) ?? []).some(modifier => modifier.kind === ts.SyntaxKind.DeclareKeyword);
}

/** A class element TypeScript emits nothing for: a `declare` or abstract
 * field, a method or accessor without a body (an overload signature or an
 * abstract member), an index signature. No class definition stage, field
 * initializer or property comes from it. */
export function isTypeOnlyClassElement(member: ts.ClassElement): boolean {
    if (ts.isIndexSignatureDeclaration(member)) return true;
    if ((ts.isMethodDeclaration(member) || ts.isGetAccessorDeclaration(member) || ts.isSetAccessorDeclaration(member)) && !member.body) return true;
    return isDeclareField(member) || ts.isPropertyDeclaration(member) &&
        (ts.getModifiers(member) ?? []).some(modifier => modifier.kind === ts.SyntaxKind.AbstractKeyword);
}

/** An auto-accessor (`accessor a = v`): a private storage field with a
 * getter and setter, not an own field. */
export function isAutoAccessorElement(member: ts.ClassElement): boolean {
    return ts.isPropertyDeclaration(member) &&
        (ts.getModifiers(member) ?? []).some(modifier => modifier.kind === ts.SyntaxKind.AccessorKeyword);
}

/** Definition-time evaluations are separate from retained constructor,
 * method and initializer bodies. All consumers walk this ordered plan. */
export function classDefinitionPlan(definition: ts.ClassLikeDeclaration): readonly ClassDefinitionStage[] {
    const stages: ClassDefinitionStage[] = [{ kind: "begin", definition }];
    for (const clause of definition.heritageClauses ?? []) {
        if (clause.token !== ts.SyntaxKind.ExtendsKeyword) continue;
        for (const heritage of clause.types) stages.push({ kind: "heritage", expression: heritage.expression });
    }
    for (const member of definition.members) {
        if (isClassConstructor(member) || member.kind === ts.SyntaxKind.SemicolonClassElement || isTypeOnlyClassElement(member)) continue;
        stages.push({ kind: "element", member,
            key: member.name && ts.isComputedPropertyName(member.name) ? member.name.expression : null });
    }
    stages.push({ kind: "complete", definition });
    return stages;
}

export function classDefinitionEvaluationExpressions(definition: ts.ClassLikeDeclaration): readonly ts.Expression[] {
    return classDefinitionPlan(definition).flatMap(stage =>
        stage.kind === "heritage" ? [stage.expression] : stage.kind === "element" && stage.key ? [stage.key] : []);
}

export function classExpressionFromDeclaration(declaration: ts.ClassDeclaration): ts.ClassExpression {
    const expression = ts.factory.createClassExpression(declaration.modifiers, declaration.name,
        declaration.typeParameters, declaration.heritageClauses, declaration.members);
    ts.setOriginalNode(expression, declaration);
    ts.setTextRange(expression, declaration);
    Object.assign(expression, { parent: declaration.parent });
    return expression;
}

export function sourceClassDefinition(expression: ts.ClassExpression): ts.ClassLikeDeclaration {
    const original = ts.getOriginalNode(expression);
    return ts.isClassDeclaration(original) ? original : expression;
}
