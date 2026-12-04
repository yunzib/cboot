export module cboot.openapi;

import std;
import cboot.core.annotations;   // Bean（组件 bean 契约）
import cboot.core.context;       // context<Ts...>（Ts... 从 hook 的 Ctx 推导）
import cboot.json;
import cboot.meta.reflect;       // members_array / nth_member_name / annotation_of
import cboot.validation;         // NotBlank / Range → schema 约束
import cboot.web.http;           // Get / Post / … 注解 + Request / Response
import cboot.web.middleware;     // request_context（参数分类，对齐绑定口径）
import cboot.web.stream;         // response_stream（参数分类，对齐绑定口径）

/**
 * @file openapi.cppm
 * @brief OpenAPI 3.0 文档契约组件（cboot.openapi）
 *
 * 组件贡献（对齐"运行时扩展固定四类"）：
 *   - bean：Endpoint（GET /openapi.json，随组件 bean 自动挂载，app 零改动）
 *   - hook：启动期（全部 bean 构造后）从 Ctx 推导 Ts...，编译期扫描控制器
 *     路由注解与 DTO 反射，生成文档写入端点 bean
 *
 * 路由提取为组件自扫（annotations_of_with_type 读取 [[=Get]] 等注解），
 * cboot.web 源码零改动——文档生成是 OpenAPI 自己的领域逻辑。
 *
 * 应用选择（不选零成本）：
 *   using components = type_list<openapi_component>;
 *
 * 覆盖范围（v1）：
 *   - paths：method + path（{x} 同 OpenAPI 语法）、summary = 控制器.方法、
 *     路径参数（段名 + integer/number/string）、JSON body 聚合体
 *     （$ref components.schemas）、200 响应（application/json）
 *   - schemas：聚合体 DTO 递归展开（optional / vector / 嵌套聚合 $ref /
 *     枚举按 string），NotBlank → required，Range → minimum/maximum；
 *     同名类型（不同命名空间）后写覆盖
 *   - 仅 dev profile：非 dev 端点恒 404（对齐 /beans 门禁语义）
 *
 * 边界：query 参数（request_context 手工取）与响应结构不可知，不生成；
 * 自引用聚合体经 visited 集合终止展开；options（title/version）v1 用
 * 默认值，不做配置键。
 */

export namespace openapi {

/** @brief 文档元信息（info 节） */
struct options {
    std::string title = "cboot API";
    std::string version = "1.0.0";
};

namespace detail {

/** @brief 类型名（schema 键；同 namespace 同名类会覆盖——模块注释边界） */
template <class T>
consteval std::string_view type_name() {
    return std::meta::identifier_of(^^T);
}

/** optional / vector 识别与去壳（编译期类型分派用） */
template <class T> struct is_optional : std::false_type {};
template <class U> struct is_optional<std::optional<U>> : std::true_type {};

template <class T> struct is_vector : std::false_type {};
template <class U, class A> struct is_vector<std::vector<U, A>> : std::true_type {};

template <class T> struct inner_type { using type = T; };
template <class U> struct inner_type<std::optional<U>> { using type = U; };
template <class U, class A> struct inner_type<std::vector<U, A>> { using type = U; };

/** @brief 叶子类型的 OpenAPI schema 片段 */
template <class P>
void fill_leaf_schema(json::value& prop) {
    using M = std::remove_cvref_t<P>;
    json::object o;
    if constexpr (std::is_same_v<M, bool>) {
        o.emplace_back("type", "boolean");
    } else if constexpr (std::is_integral_v<M>) {
        o.emplace_back("type", "integer");
    } else if constexpr (std::is_floating_point_v<M>) {
        o.emplace_back("type", "number");
    } else if constexpr (std::is_enum_v<M>) {
        o.emplace_back("type", "string");          // 枚举按名（v1 不列值）
    } else if constexpr (std::is_aggregate_v<M> && !std::is_array_v<M>) {
        o.emplace_back("$ref", "#/components/schemas/"
                                   + std::string(type_name<M>()));
    } else {                                       // string / string_view / 兜底
        o.emplace_back("type", "string");
    }
    prop = std::move(o);
}

/** @brief 前置声明：fill_property_schema 与 fill_schema 相互递归 */
template <class T>
void fill_schema(json::value& schemas, std::vector<std::string>& visited);

/** @brief 字段 schema（vector → array / optional 去壳 / 聚合 $ref + 递归） */
template <class P>
void fill_property_schema(json::value& prop, json::value& schemas,
                          std::vector<std::string>& visited) {
    using M = std::remove_cvref_t<P>;
    if constexpr (is_vector<M>::value) {
        using Inner = typename inner_type<M>::type;
        json::object arr;
        arr.emplace_back("type", "array");
        json::value items;
        fill_property_schema<Inner>(items, schemas, visited);
        arr.emplace_back("items", std::move(items));
        prop = std::move(arr);
    } else if constexpr (is_optional<M>::value) {
        using Inner = typename inner_type<M>::type;
        fill_property_schema<Inner>(prop, schemas, visited);
    } else if constexpr (std::is_aggregate_v<M> && !std::is_array_v<M>
                         && !std::is_same_v<M, std::string>) {
        fill_schema<M>(schemas, visited);          // 先注册再引用
        fill_leaf_schema<M>(prop);
    } else {
        fill_leaf_schema<M>(prop);
    }
}

/** @brief 第 I 字段类型（单值访问器：info 数组下标在 consteval 体内完成，
 *  下标产物不直接进 lambda/模板实参——GCC16 会判"值不可用"） */
template <class T, std::size_t I>
consteval std::meta::info nth_field_type() {
    constexpr auto mems = members_array<^^T>();
    return std::meta::type_of(mems[I]);
}

/** @brief 字段校验注解的 consteval 单值访问器（全部常量语境内读值） */
template <class T, std::size_t I>
consteval bool has_notblank() {
    constexpr auto mems = members_array<^^T>();
    return annotation_of<validation::NotBlank>(mems[I]).has_value();
}

template <class T, std::size_t I>
consteval bool has_range() {
    constexpr auto mems = members_array<^^T>();
    return annotation_of<validation::Range>(mems[I]).has_value();
}

template <class T, std::size_t I>
consteval std::int64_t range_min() {
    constexpr auto mems = members_array<^^T>();
    constexpr auto r = annotation_of<validation::Range>(mems[I]);
    return r->min;
}

template <class T, std::size_t I>
consteval std::int64_t range_max() {
    constexpr auto mems = members_array<^^T>();
    constexpr auto r = annotation_of<validation::Range>(mems[I]);
    return r->max;
}

/**
 * @brief 聚合体 T 的 schema（注册进 components.schemas；visited 防环）
 *
 * 字段反射：members_array + nth_member_name（无实例编译期遍历）；
 * NotBlank → required；Range → minimum / maximum。
 */
template <class T>
void fill_schema(json::value& schemas, std::vector<std::string>& visited) {
    const std::string name(type_name<T>());
    if (std::find(visited.begin(), visited.end(), name) != visited.end())
        return;
    visited.push_back(name);

    json::object o;
    o.emplace_back("type", "object");
    json::object props;
    json::array required;

    [&]<std::size_t... I>(std::index_sequence<I...>) {
        ([&] {
            constexpr std::string_view field = nth_member_name<T, I>();

            json::value prop;
            fill_property_schema<type_of_t<nth_field_type<T, I>()>>(
                prop, schemas, visited);
            json::object& po = prop.as_object();
            if constexpr (has_notblank<T, I>())
                required.emplace_back(std::string(field));
            if constexpr (has_range<T, I>()) {
                po.emplace_back("minimum", range_min<T, I>());
                po.emplace_back("maximum", range_max<T, I>());
            }
            props.emplace_back(std::string(field), std::move(prop));
        }(), ...);
    }(std::make_index_sequence<member_count<T>()>{});

    o.emplace_back("properties", std::move(props));
    if (!required.empty()) o.emplace_back("required", std::move(required));
    schemas.as_object().emplace_back(name, json::value(std::move(o)));
}

// ── 路由注解自扫（OpenAPI 领域逻辑；对齐 routing 绑定口径）───────────
//
// GCC16 纪律：注解派生数据（string_view 指向注解 char 数组）不出 consteval
// 聚合描述符，一律"单值访问器 + 即取即用"（nth_handler / nth_method /
// nth_path / nth_param 同 routing nth_* 拆分手法），调用点内联立即调用。

// 参数类型剥离 cv/引用（GCC16：substitute 产出别名形态，须 dealias 收尾）
consteval std::meta::info strip_type(std::meta::info t) {
    return std::meta::dealias(
        std::meta::substitute(^^std::remove_cvref_t, {t}));
}

/** @brief 成员函数是否路由 handler（is_route_fn 同 routing 口径） */
consteval bool is_route_fn(std::meta::info m) {
    return std::meta::is_function(m) && std::meta::is_class_member(m)
        && !std::meta::is_static_member(m)
        && (std::meta::annotations_of_with_type(m, ^^Get).size() > 0
            || std::meta::annotations_of_with_type(m, ^^Post).size() > 0
            || std::meta::annotations_of_with_type(m, ^^Put).size() > 0
            || std::meta::annotations_of_with_type(m, ^^Delete).size() > 0
            || std::meta::annotations_of_with_type(m, ^^Patch).size() > 0);
}

/** @brief 方法注解 → (method, path_name)；无注解返回 nullopt
 *  path_name 按值随 pair 拷出（string_view 指向 consteval 局部不可逃逸） */
consteval std::optional<std::pair<http_method, path_name>>
route_annotation_of(std::meta::info m) {
    if (auto g = annotation_of<Get>(m))    return std::pair{http_method::get,   g->path};
    if (auto p = annotation_of<Post>(m))   return std::pair{http_method::post,  p->path};
    if (auto u = annotation_of<Put>(m))    return std::pair{http_method::put,   u->path};
    if (auto d = annotation_of<Delete>(m)) return std::pair{http_method::del,   d->path};
    if (auto a = annotation_of<Patch>(m))  return std::pair{http_method::patch, a->path};
    return std::nullopt;
}

/** @brief 控制器 T 的路由 handler 个数（0 = 非控制器 bean） */
template <class T>
consteval std::size_t route_count() {
    std::size_t n = 0;
    for (auto m : std::meta::members_of(^^T, std::meta::access_context::unchecked()))
        if (is_route_fn(m)) ++n;
    return n;
}

/** @brief 第 I 个路由 handler（单值 consteval 访问器） */
template <class T, std::size_t I>
consteval std::meta::info nth_handler() {
    std::size_t seen = 0;
    for (auto m : std::meta::members_of(^^T, std::meta::access_context::unchecked())) {
        if (!is_route_fn(m)) continue;
        if (seen == I) return m;
        ++seen;
    }
    throw "cboot.openapi: route index out of range";
}

template <class T, std::size_t I>
consteval http_method nth_method() {
    return route_annotation_of(nth_handler<T, I>())->first;
}

template <class T, std::size_t I>
consteval path_name nth_path() {
    return route_annotation_of(nth_handler<T, I>())->second;
}

/** @brief 第 I 路由 handler 的参数个数 */
template <class T, std::size_t I>
consteval std::size_t param_count() {
    return std::meta::parameters_of(nth_handler<T, I>()).size();
}

/** @brief 第 I 路由第 J 参数类型（strip 引用/cv；下标在访问器内部完成） */
template <class T, std::size_t I, std::size_t J>
consteval std::meta::info nth_param() {
    return strip_type(
        std::meta::type_of(std::meta::parameters_of(nth_handler<T, I>())[J]));
}

/** @brief 框架注入参数（Request / request_context / response_stream）：
 *  由 dispatch 供给，不进文档 */
template <class P>
inline constexpr bool is_framework_param_v =
    std::is_same_v<P, Request> || std::is_same_v<P, web::request_context>
    || std::is_same_v<P, web::response_stream>;

/** @brief 路径参数标量（对齐 routing is_path_param_type 口径） */
template <class P>
inline constexpr bool is_path_param_v =
    (std::is_integral_v<P> && !std::is_same_v<P, bool>)
    || std::is_floating_point_v<P>
    || std::is_same_v<P, std::string> || std::is_same_v<P, std::string_view>;

/** @brief 路径参数类型 → OpenAPI schema type 名 */
template <class P>
consteval std::string_view param_type_name() {
    if constexpr (std::is_floating_point_v<P>) {
        return "number";
    } else if constexpr (std::is_same_v<P, std::string>
                         || std::is_same_v<P, std::string_view>) {
        return "string";
    } else {
        return "integer";                          // integral 且非 bool
    }
}

/** @brief method 名 → OpenAPI 键（小写：GET → get） */
std::string lower_method(std::string_view m) {
    std::string out(m);
    for (char& c : out)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return out;
}

/**
 * @brief 单参数展开（独立命名模板：routing make_arg 同款手法——
 * 复杂结构内联进多层嵌套 fold 会触发 GCC16 ICE）
 *
 * 分类对齐 routing 绑定口径：框架注入参数跳过；聚合体 = JSON body；
 * 路径参数标量按声明序逐段消费 {x} 段名。
 */
template <class T, std::size_t R, std::size_t J>
void fill_param(json::array& params, json::object& body_ref, bool& has_body,
                std::size_t& seg_i, json::value& schemas,
                std::vector<std::string>& visited,
                const std::vector<std::string>& segs) {
    using P = type_of_t<nth_param<T, R, J>()>;
    if constexpr (is_framework_param_v<P>) {
        // Request / request_context / response_stream：框架注入，不进文档
    } else if constexpr (std::is_aggregate_v<P> && !std::is_array_v<P>) {
        // JSON body 聚合体
        fill_schema<P>(schemas, visited);
        body_ref = json::object{
            {"$ref", "#/components/schemas/" + std::string(type_name<P>())}};
        has_body = true;
    } else if constexpr (is_path_param_v<P>) {
        json::object p;
        p.emplace_back("name", segs.at(seg_i++));
        p.emplace_back("in", "path");
        p.emplace_back("required", true);
        p.emplace_back("schema",
                       json::object{{"type",
                                     std::string(param_type_name<P>())}});
        params.emplace_back(std::move(p));
    }
}

/** @brief 单路由展开（独立命名模板，同上 ICE 规避） */
template <class T, std::size_t R>
void fill_route(json::object& paths, json::value& schemas,
                std::vector<std::string>& visited) {
    // 即取即用（注解派生数据不做 constexpr 聚合描述符；path_name
    // 按值出 consteval 后 .view() 即取，route_tags 同款）
    const std::string upper(method_name(nth_method<T, R>()));
    const std::string pth(nth_path<T, R>().view());

    json::object op;
    op.emplace_back("tags", json::array{upper});
    op.emplace_back("summary",
                    std::string(type_name<T>()) + "."
                        + std::string(
                            std::meta::identifier_of(nth_handler<T, R>())));

    // {x} 段名（按出现顺序；路径参数按声明序逐段消费）
    std::vector<std::string> segs;
    for (std::size_t i = 0; i < pth.size();) {
        if (pth[i] != '{') {
            ++i;
            continue;
        }
        const std::size_t j = pth.find('}', i);
        segs.emplace_back(pth.substr(i + 1, j - i - 1));
        i = j + 1;
    }

    json::array params;
    json::object body_ref;
    bool has_body = false;
    std::size_t seg_i = 0;                         // 第 k 个路径参数 ← 第 k 段

    [&]<std::size_t... J>(std::index_sequence<J...>) {
        (fill_param<T, R, J>(params, body_ref, has_body, seg_i, schemas,
                             visited, segs), ...);
    }(std::make_index_sequence<param_count<T, R>()>{});

    if (!params.empty()) op.emplace_back("parameters", std::move(params));
    if (has_body)
        op.emplace_back(
            "requestBody",
            json::object{{"required", true},
                         {"content",
                          json::object{
                              {"application/json",
                               json::object{{"schema",
                                             std::move(body_ref)}}}}}});
    op.emplace_back(
        "responses",
        json::object{{"200",
                      json::object{{"description", "OK"},
                                   {"content",
                                    json::object{{"application/json",
                                                  json::object{}}}}}}});

    // 同 path 多 method 合并到同一键
    json::value* path_val = nullptr;
    for (auto& [k, v] : paths)
        if (k == pth) {
            path_val = &v;
            break;
        }
    if (path_val == nullptr) {
        paths.emplace_back(pth, json::object{});
        path_val = &paths.back().second;
    }
    path_val->as_object().emplace_back(lower_method(upper), std::move(op));
}

/**
 * @brief 从 Ctx（= context<Ts...>）生成 OpenAPI 3.0 文档 JSON
 *
 * 遍历 bean 清单：激活 + 有路由注解的控制器展开 paths（同 path 多 method
 * 合并到同一键）；body 聚合体收集进 components.schemas。输出顺序 =
 * bean 清单序 × 路由声明序，稳定。
 */
template <class Ctx>
std::string build_document(const Ctx& ctx, const options& opt) {
    json::object root;
    root.emplace_back("openapi", "3.0.3");
    root.emplace_back("info", json::object{
        {"title", opt.title}, {"version", opt.version}});
    json::object paths;
    json::value schemas(json::object{});
    std::vector<std::string> visited;

    [&]<std::size_t... Is>(std::index_sequence<Is...>) {
        ([&] {
            using T = typename Ctx::template bean_type<Is>;
            if (!ctx.template is_active<Is>()) return;
            [&]<std::size_t... R>(std::index_sequence<R...>) {
                (fill_route<T, R>(paths, schemas, visited), ...);
            }(std::make_index_sequence<route_count<T>()>{});
        }(), ...);
    }(std::make_index_sequence<Ctx::bean_count>{});

    root.emplace_back("paths", std::move(paths));
    root.emplace_back("components", json::object{
        {"schemas", std::move(schemas)}});
    return json::dump(json::value(std::move(root)));
}

} // namespace detail

// ==================== 端点 bean 与 hook ====================

/**
 * @brief OpenAPI 文档端点（组件唯一 bean；路由随组件 bean 自动挂载）
 *
 * 仅 dev profile 提供文档（hook 安装时判定）；非 dev / 未生成 → 404。
 */
class [[=Bean{}]] Endpoint {
public:
    /** @brief hook 安装期写入生成好的文档（启动期一次） */
    void set_document(std::string doc, bool dev) {
        doc_ = std::move(doc);
        dev_ = dev;
    }

    [[=Get{"/openapi.json"}]]
    Response doc() const {
        if (!dev_ || doc_.empty()) {
            Response r = Response::text("not found");
            r.status = 404;
            return r;
        }
        Response r;
        r.body = doc_;                 // content_type 默认 application/json
        return r;
    }

private:
    std::string doc_;
    bool dev_ = false;
};

/**
 * @brief 组件 hook：从 Ctx 推导 Ts...，编译期扫描路由 / DTO 生成文档
 *
 * 在全部 bean 构造完成后运行（hook 契约时序）；写入端点 bean。
 */
struct hook {
    template <class Ctx>
    struct instance {
        explicit instance(Ctx& ctx) {
            const bool dev = ctx.has_profile("dev");
            std::string doc;
            if (dev) doc = detail::build_document(ctx, options{});
            ctx.template get<Endpoint>().set_document(std::move(doc), dev);
        }
    };
};

} // namespace openapi

/**
 * @brief 契约组件描述符：贡献文档端点 bean + 生成 hook
 *
 * 应用选择（不选零成本）：
 *   using components = type_list<openapi_component>;
 */
export struct openapi_component {
    static constexpr bean_name name{"openapi"};
    using beans = type_list<openapi::Endpoint>;
    using hooks = type_list<openapi::hook>;
    using dependencies = type_list<>;
};
