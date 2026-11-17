// cupel.rt —— 运行时域伞模块（§4 对象模型与内存层）。
// 分区：:object（对象头与三色位）/ :heap（Slab bump + poison）/ :memory（线性内存）。
export module cupel.rt;

export import :object;
export import :heap;
export import :memory;
