function makeOwner(): any {
    class Local { constructor(public field: any = 1) {} }
    return Local;
}
const Owner = makeOwner();
console.log(new Owner().field, new Owner(2).field, Object.keys(new Owner()).join(","));
