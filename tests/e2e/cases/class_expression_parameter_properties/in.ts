const Constructor = class { #hidden = 0; constructor(public value: number = 1, private label = "c") {} describe() { return this.label + this.value + this.#hidden; } };
console.log(new Constructor().value, new Constructor(5).describe(), Object.keys(new Constructor()).join(","));
