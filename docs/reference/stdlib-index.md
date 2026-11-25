# 标准库成员索引（§8）

> 由 `tools/ci/gen_stdlib_index.py` 从 `Tests/Unit/feature_map.tsv` 生成，**勿手改**。
> 每一行对应一条已登记的标准库能力；状态列与 feature_map 同步。

共 170 条。

| 特性 | 成员/能力 | 状态 | 测试 |
|---|---|---|---|
| `SEM-BUILTIN-001` | println 实参约束（格式串必须字面量） | done | `Tests/Unit/sema/type_test.cpp` |
| `LOW-PRINT-001` | println 导入集合与长度前缀字符串池 | done | `Tests/Unit/lower/print_lower_test.cpp` |
| `LOW-PRINT-002` | print 不追加换行（不导入 print_nl） | done | `Tests/Unit/lower/print_lower_test.cpp` |
| `LOW-PRINT-003` | '{{' 转义为字面量花括号 | done | `Tests/Unit/lower/print_lower_test.cpp` |
| `LOW-PRINT-004` | 按实参类型精确选择 print_* 导入 | done | `Tests/Unit/lower/print_lower_test.cpp` |
| `LOW-PRINT-005` | 重复导入去重 | done | `Tests/Unit/lower/print_lower_test.cpp` |
| `STD-VECTOR-001` | std::vector<T> 的 push_back 与 size（元素在宿主堆上） | done | `Tests/Unit/lang/exception_test.cpp` |
| `STD-VECTOR-003` | 容器整体拷贝被拒绝（`w := v` 报 E_LOW_0300，不给空容器） | done | `Tests/Unit/lang/exception_test.cpp` |
| `FEAT-STD-001` | std::vector<T> 子集：标量元素（i64/f64 等，8 字节宽度）初始化列表 / push_back / size / 下标读写；map/string/pair 元素随 §17.2 交付 | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-SORT` | vector.sort(cmp)：标量元素冒泡排序（O(n²) 为 v0.1 诚实边界），比较器必须 (T,T)->bool | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-GC-005` | `std::optional<T>`（T 限 @managed，4 字节句柄、0=空）与托管元素容器：vector<Node> 存句柄、`this` 表达式、容器不持元素析构 | done | `Tests/Unit/lang/gc_test.cpp` |
| `STD-VECTOR-004` | 用户类型元素的下标访问给出元素地址（`vs[0].x` 不再恒为 0） | done | `Tests/Unit/lang/container_test.cpp` |
| `STD-VECTOR-005` | 聚合元素整体赋值按 sizeof(T) 位搬（不写坏 f64 后半截） | done | `Tests/Unit/lang/container_test.cpp` |
| `STD-VECTOR-006` | `c := vs[0]` 按 @value 值语义拷贝构造，改副本不影响元素 | done | `Tests/Unit/lang/container_test.cpp` |
| `STD-VECTOR-007` | 容器套容器：外层元素是内层容器的 12 字节头（ptr/len/cap）；两层下标、push_back 按元素语义深拷贝（源保持完整）、表达式位置字面量；内层元素带析构责任即编译错误 | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-004` | `std::map<std::string, 标量>`：宿主侧有序表句柄、`m[k] += v`（缺失键插 0）、size、`for m do (kv)` 产出 `std::pair` 快照 | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-005` | `string.split_whitespace()` → `std::vector<std::string>`（12 字节头落帧内临时槽） | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-006` | `vector.resize(n)`：v0.3 只做截断（len = min(len, n)） | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-007` | string.find(needle) -> i64（-1 不存在）/ string.substr(start,len) -> string | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-008` | string.starts_with / ends_with / contains；string.replace(from,to) 替换全部 | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-009` | string.trim（去首尾空白）/ string.append(t)（拼接返回新串） | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-010` | std::set<i64>：宿主有序集合句柄，insert / contains / size | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-011` | std::set<i64> 有序迭代：`for s do (v)` 按下标取 value_at | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-012` | std::map contains(key) / erase(key)（缺键 no-op） | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-013` | std::map 下标直接赋值 `m[k] = v`（与 `+=` 并存） | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-014` | vector.clear / vector.empty（直接读写 12 字节头的 len） | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-015` | std::set erase(v) / clear() | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-016` | optional<@managed>.has_value / value_or（空取默认值） | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-017` | string.to_upper / to_lower（ASCII 大小写） | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-018` | string.insert(pos,text) / erase(pos,len) | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-019` | string.split(sep) -> vector<string>（保留空段） | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-020` | vector.first / vector.last（读首/末元素） | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-021` | std::map empty / clear | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-022` | 值类型 optional<i64>：16 字节 {flag,value} 装箱，has_value/value_or，赋值装箱 | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-023` | 值类型 optional<std::string>：装箱/赋值/has_value/value_or | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-025` | vector.index_of(value) -> i64 / vector.contains(value) -> bool（线性扫描） | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-026` | vector.capacity / vector.reserve（扩容并保留元素） | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-027` | string.empty() -> bool（空字面量按 0 句柄处理） | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-028` | map.get_or(key, default) -> V | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-029` | map<string, f64>：值按位存 i64，读写 reinterpret，get_or 同步支持 | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-030` | std::format 基础 `{}` 占位（字符串/整数实参，字面量格式串） | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-031` | std::format 浮点/布尔实参（str_from_f64 / true·false 分支） | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-032` | vector.insert(index,value) / vector.erase(index)（含自动扩容/左移） | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-033` | string.repeat(n)（n=0/空串返回空） | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-034` | map<string,string>：字符串句柄按 i32 存取（含 get_or） | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-035` | map 迭代支持 string / f64 值（pair 快照按位读写） | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-036` | map<i64,V>：整数键十进制串编码，下标/contains/erase/get_or/迭代还原 | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-037` | optional<T>.value()（空则 bad_optional_access trap） | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-038` | std::format 的 `{{` / `}}` 转义与未闭合诊断 | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-039` | vector.shrink_to_fit（cap 降到 len） | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-040` | std::format 的 `{:x}` 十六进制与 `{:.Nf}` 定点说明符 | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-041` | std::format 宽度/对齐 `{:N}` / `{:<N}` / `{:>N}` / `{:^N}` | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-042` | vector.reverse（按元素宽度原地交换） | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-043` | string.rfind(needle) -> i64（-1=不存在） | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-044` | vector.sort() 无比较器默认升序（整数/布尔元素；浮点需比较器） | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-045` | vector<f64>.sort() 默认升序（f64 scratch 换位） | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-046` | vector.emplace_back 作为 push_back 的别名 | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-047` | map.keys() -> vector<K>（string / i64 键快照） | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-048` | map.values() -> vector<V>（i64/f64/string 值快照） | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-049` | vector.swap（交换 12 字节头） | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-050` | vector.assign(n, value)（重设长度并填充） | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-051` | string.substr(pos) 默认截到末尾（arity 1..2） | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-052` | string.find(needle, start)（从 start 起查找） | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-053` | string.trim_start / trim_end（单侧空白裁剪） | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-054` | string.count(needle)（非重叠匹配数） | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-055` | string.replace_first(from,to)（只替换第一处） | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-056` | std::format 的 `{:d}` 显式十进制说明符 | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-057` | std::format 的 `{:b}` 二进制说明符 | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-058` | std::format 的 `{:o}` 八进制说明符 | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-059` | std::format 填充字符（`{:0>5}` / `{:*^7}`） | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-060` | std::format 的 `{:+}` 符号说明符 | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-061` | std::format 的 `{:#x}` 十六进制前缀说明符 | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-062` | std::format 的 `{:e}` 科学计数法说明符 | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-063` | set.values() -> vector<i64>（升序快照） | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-064` | std::format 的 `{:g}` 通用浮点说明符 | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-065` | std::format 的 `{:f}` 定点说明符（默认 6 位） | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-066` | string.compare(other) -> i64（字典序符号） | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-067` | vector.resize 放大零填充 / 截断 | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-068` | std::format 组合宽度+精度（`{:>8.2f}` / `{:<8.1f}`） | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-069` | vector<std::string> 的 push_back 与带比较器 sort | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-070` | vector<i32> 默认升序（4 字节元素换位路径） | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-071` | vector<f32> 默认升序（f32 换位暂存） | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-072` | vector<std::string> 无比较器默认字典序升序 | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-073` | vector<string>.contains/index_of 按内容比较 | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-074` | string.split(sep, limit)（最多 limit 段，最后一段保留余串） | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-075` | vector<string>.insert 中间插入 | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-076` | std::format 组合宽度+整数进制（`{:>5d}` / `{:<5x}` / `{:^5b}`） | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-077` | std::format 组合宽度+字符串（`{:>5s}` / `{:<5s}` / `{:^5s}`） | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-078` | 空 map 的 keys()/values() 快照 | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-079` | vector.fill(value) 全区间填充 | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-080` | string.replace_last(from,to) 只替换最后一处 | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-081` | string.find_last_of(chars) | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-082` | string.find_first_of(chars) | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-083` | string.find_first_not_of / find_last_not_of | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-084` | std::format 的 `{:#b}` / `{:#o}` 前缀说明符 | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-085` | std::format 的 `{:c}` 字符说明符 | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-087` | std::format 组合宽度+字符（`{:>3c}`） | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-089` | std::fs_exists(path) | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-090` | std::fs_is_directory(path) | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-091` | std::fs_current_path() | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-092` | std::fs_file_size(path)（成功=字节数，失败=-1） | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-093` | std::fs_create_directory(path) | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-094` | std::fs_remove(path) | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-095` | std::fs_read_text(path) | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-096` | std::fs_write_text(path, text) | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-097` | std::fs_rename(from, to) | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-098` | std::fs_copy_file(from, to) | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-099` | std::env_get(name) | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-100` | std::env_set(name, value) | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-101` | std::process_id() | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-102` | std::process_sleep_ms(ms) | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-103` | std::time_now_ms() 单调时钟 | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-104` | std::time_unix_ms() 墙钟毫秒 | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-105` | std::fs_read_dir(path) -> vector<string> | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-106` | std::fs_join(a, b) | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-107` | std::fs_parent(path) | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-108` | std::fs_filename(path) | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-109` | std::fs_extension(path) | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-110` | std::fs_stem(path) | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-111` | std::fs_absolute(path) | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-112` | std::fs_is_file(path) | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-113` | std::fs_relative(path, base) | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-114` | std::fs_canonical(path) | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-115` | std::fs_temp_directory() | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-116` | std::fs_remove_all(path) | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-117` | std::fs_copy_directory(from, to) | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-118` | std::fs_create_directories(path) | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-119` | std::fs_hard_link(from, to) | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-120` | std::fs_resize_file(path, size) | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-121` | std::fs_last_write_ms(path) | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-122` | std::fs_is_symlink(path) | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-123` | std::fs_read_symlink(path) | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-124` | std::fs_is_empty(path) | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-125` | std::optional<T>::reset() | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-126` | std::optional<T>::emplace(v) | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-127` | std::expected<T,E>::emplace(v) | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-128` | std::fs_set_current_path(path) | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-129` | std::net_hostname() | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-130` | std::fs_read_lines(path) -> vector<string> | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-131` | std::fs_append_text(path, text) | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-132` | std::fs_write_lines(path, vector<string>) | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-133` | std::env_names() | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-134` | std::env_remove(name) | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-135` | std::env_has(name) | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-136` | std::string::replace_all(old, new) | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-137` | std::set<T>::empty() | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-NET-001` | TCP 回环：listen/port/connect/accept/send/recv/close 全链路 | done | `Tests/Unit/lang/net_test.cpp` |
| `FEAT-NET-002` | std::net_resolve DNS 解析（localhost 含回环地址） | done | `Tests/Unit/lang/net_test.cpp` |
| `FEAT-NET-003` | 网络无效句柄的确定返回（send=-1 / recv 空串 / close=false / accept=-1） | done | `Tests/Unit/lang/net_test.cpp` |
| `FEAT-NET-004` | std::net_poll 多 fd 就绪：连接到来时监听 fd 可读、accept 后归零、空列表为 0 | done | `Tests/Unit/lang/net_test.cpp` |
| `FEAT-STR-INTERP-003` | 字符串插值作为值：运行期按段拼接，整数段走 str_from_i64（浮点/布尔待 §8 fmt 运行时） | done | `Tests/Unit/lang/chan_test.cpp` |
| `FEAT-STD-138` | `std::to_string(x)`：整数/浮点/布尔/字符串 → string（走 str_from_i64/str_from_f64） | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-139` | `std::min`/`std::max`/`std::abs`：整数用 select（操作数只求值一次）、浮点走 f64.min/max/abs | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-140` | `std::format` 整数进制 `{:x}`/`{:b}`/`{:o}` 与宽度/对齐 `{:5d}` | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-141` | `std::println`/`std::print` 的 `{:spec}` 占位：`:x`/`:b`/`:o` 与 `:.Nf` | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-142` | `std::println` 的宽度/对齐：`{:5d}`/`{:<5d}`/`{:>5d}`/`{:^5d}` 与 `{:5x}`/`{:8.2f}`（走 str_pad） | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-143` | `std::to_i64(s)`：字符串解析为 i64（正负号；失败为运行时陷阱） | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-147` | `std::set<f64>` 元素按位型存（1.5/1.6 不再被数值截断塌成一个） | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-148` | `for s do (v)` 支持 `std::set<f64>`：按位型还原为 f64 并按值排序迭代 | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-149` | `std::optional<f64>`：声明/赋值/emplace/value/value_or 全链路按位型存取 | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-150` | `for m do (kv)` 支持 `map<f64, V>`：键解析回 f64 写进 pair 快照 | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-151` | `map<f64,V>.keys()` 返回真正的 f64（文本解析回 double 位型，不再读出 0.0） | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-152` | `vector<f64>.index_of/contains` 按位型比较（不再恒 -1/false） | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-155` | `map<bool,V>.keys()` 返回真正的布尔快照（不再两个都是 true） | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-156` | `for m do (kv)` 支持 `map<bool, V>`（键解析回收窄成 1 字节布尔字段） | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-157` | `set<f64>.values()` 元素类型跟随集合元素（vector<f64>，不再返回位型 i64） | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-159` | `for s do (v)` 支持 `std::set<bool>`（8 字节 0/1 收窄回布尔槽） | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-145` | `std::map<f64, V>` 键按格式化文本区分（1.5/2.5 不塌成一个键） | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-146` | `std::map<bool, V>` 的 true/false 是两个不同键 | done | `Tests/Unit/lang/container_test.cpp` |
| `FEAT-STD-144` | `std::to_f64(s)`：字符串解析为 f64（小数/负号/科学计数法；失败为运行时陷阱） | done | `Tests/Unit/lang/container_test.cpp` |
