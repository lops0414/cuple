// cupel.syntax —— 语法域伞模块（域内只做转发，不含实现）。
//
// 关于 :coro：设计稿 §17.2 第 2 条把它定为"内部设施、不对外导出"。
// 这里改为导出，理由记录在 docs/deviations.md：
//   C++20 具名分区**只能**由所属模块的单元 import，外部无法 `import cupel.syntax:coro;`。
//   若坚持不导出，则 §18.1 要求的 coro_arena_test 无法存在（分区对测试不可达），
//   而协程帧/arena 恰恰是 §21.5 认定"最危险的 UAF 类别"。
//   权衡后选择：导出（约定为 internal，仅供测试与工具使用），保住可测性。
//   伞模块不转发它的任何别名，业务代码仍只按 :ast/:lex/:parser 使用语法域。
export module cupel.syntax;

export import :ast;
export import :lex;
export import :parser;
export import :coro;
