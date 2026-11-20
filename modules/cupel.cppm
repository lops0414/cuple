// cupel —— 伞模块（§17.2 第 5 条）。
// 仅供宿主程序一次性引入全部功能域；内部代码**禁止** `import cupel;`，
// 只能 import 具体域模块，否则依赖图会塌陷成一张完全图（§17.5）。
export module cupel;

export import cupel.core;
export import cupel.syntax;
export import cupel.sema;
export import cupel.wasm;
export import cupel.abi;
export import cupel.lower;
export import cupel.rt;
export import cupel.interp;
export import cupel.interop;
export import cupel.host;
