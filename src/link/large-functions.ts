/** GCC's -O2 is superlinear in the size of one function: a generated
 * function of several megabytes (an async function's state machine over
 * thousands of locals, a module body with thousands of declarations) takes
 * minutes to optimize, while the rest of the program compiles in seconds.
 * Such code is one-time setup that gains little from the heavier passes, so
 * a top-level function definition whose C text exceeds `limit` bytes is
 * marked TSC_LARGE_FUNCTION (runtime/tsc_runtime.h: GCC's optimize("O1")
 * without tree-ccp, whose propagation over a large function's setjmp
 * abnormal edges is superlinear as well; nothing elsewhere).
 *
 * The abnormal edges also make a smaller function expensive: each exception
 * frame (TSC_TRY_FRAME, a setjmp receiver) gives every call in the function
 * an edge to it, and tree-ccp's cost follows those edges, not the text size.
 * A 164 KB module body with 4 frames and about 1,700 calls spent 442 of 460
 * seconds in tree-ccp, and 13 seconds in all once marked. A definition whose
 * frames times calls reach `abnormalLimit` is therefore marked as well.
 *
 * Both measures are the definition's own text, so the policy is the same for
 * any statement count or nesting. A definition is a column-0 line ending in
 * `) {` through the next column-0 `}`. */
const CALL = /\b([A-Za-z_][A-Za-z_0-9]*)\s*\(/g;
const NOT_CALLS = new Set(["if", "for", "while", "switch", "return", "sizeof", "_Alignof", "defined", "TSC_TRY_FRAME"]);

export function tierLargeFunctions(c: string, limit = 1 << 20, abnormalLimit = 4096): string {
    const lines = c.split("\n");
    let start = -1, size = 0, frames = 0, calls = 0;
    for (let index = 0; index < lines.length; index++) {
        const line = lines[index]!;
        if (start < 0) {
            if (/^[A-Za-z_][^;#]*\) \{$/.test(line)) { start = index; size = 0; frames = 0; calls = 0; }
            else continue;
        } else {
            for (const match of line.matchAll(CALL)) {
                if (match[1] === "TSC_TRY_FRAME") frames++;
                else if (!NOT_CALLS.has(match[1]!)) calls++;
            }
        }
        size += line.length + 1;
        if (line === "}") {
            if (size > limit || frames > 0 && frames * calls >= abnormalLimit) lines[start] = "TSC_LARGE_FUNCTION " + lines[start];
            start = -1;
        }
    }
    return lines.join("\n");
}
