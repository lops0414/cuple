// cupel.core —— 域伞模块：只做分区转发，不承载实现（§17.2-4）。
// 分区结构：:types（基础类型与诊断）/ :leb128（变长整数）/ :sanitize（ASan poison 协议）。
export module cupel.core;

export import :types;
export import :leb128;
export import :sanitize;
