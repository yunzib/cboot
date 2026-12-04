/**
 * @file openapi_smoke.cpp
 * @brief cboot.openapi 契约组件冒烟测试
 *
 * 覆盖：
 *   - 文档生成：paths（多 method 合并同 path）、路径参数（段名 + 类型）、
 *     summary（控制器.方法）、requestBody
 *     $ref、DTO schema（optional 去壳 / vector→array / 嵌套聚合 $ref /
 *     NotBlank→required / Range→minimum+maximum）、输出为合法 JSON
 *   - profile 过滤：非 dev bean 的路由不进文档
 *   - 端点 bean：dev 返回文档、非 dev 恒 404
 *   - hook：从 context<Ts...> 生成并写入端点（dev 门禁联动）
 *   - 组件闭包：openapi_component 经 application 装配
 */
import cboot.app;
import cboot.config;
import cboot.json;
import cboot.openapi;
import cboot.validation;
import std;

namespace {

bool check(bool ok, int code) {
    if (ok) return true;
    std::println("OPENAPI SMOKE: FAIL at {}", code);
    return false;
}

struct Address {                       // 嵌套聚合（$ref 展开）
    std::string city;
};

struct CreateUser {                    // body DTO：校验注解 / optional / vector / 嵌套
    [[=validation::NotBlank{}]] std::string name;
    [[=validation::Range{.min = 18, .max = 120}]] int age{};
    std::optional<std::string> nick;
    std::vector<std::string> tags;
    Address addr;
};

class [[=Bean{}]] UserApi {            // 控制器：路径参数 + body
public:
    [[=Get{"/users/{id}"}]]
    Response get_user(int id) { return Response::text("user"); }

    [[=Post{"/users/{id}/profile"}]]
    Response save_profile(int id, const CreateUser& in) {
        return Response::text("ok");
    }

    [[=Get{"/users/{id}/fields/{field}"}]]
    Response get_field(int id, std::string field) { return Response::text("f"); }
};

class [[=Bean{}]] [[=Profile{"prod"}]] ProdApi {   // 非 dev bean：路由不进文档
public:
    [[=Get{"/prod-only"}]]
    Response prod() { return Response::text("p"); }
};

using Ctx = context<UserApi, ProdApi>;
// hook 契约把文档写进 Endpoint bean → hook 测试的 ctx 须含组件 bean
// （真实应用经组件装配天然包含；此处镜像该闭包）
using HookCtx = context<UserApi, ProdApi, openapi::Endpoint>;

} // namespace

struct OpenapiApp : application<OpenapiApp> {
    using components = type_list<openapi_component>;
};

int main(int argc, char**) {
    Ctx ctx;

    // ── 1. 文档生成：合法 JSON + 关键结构 ───────────────────────────────
    {
        const std::string doc = json::dump(   // 语法合法性：parse 不抛即合法
            json::parse(openapi::detail::build_document(ctx,
                                                        openapi::options{})));
        if (!check(doc.contains("\"openapi\":\"3.0.3\""), 20)) return 20;
        if (!check(doc.contains("\"/users/{id}\""), 21)) return 21;
        if (!check(doc.contains("\"post\"") && doc.contains("\"get\""), 22))
            return 22;
        // 三条路由全在（自扫注解：method + path 即取即用）
        if (!check(doc.contains("\"/users/{id}/profile\""), 5)) return 5;
        if (!check(doc.contains("\"/users/{id}/fields/{field}\""), 6)) return 6;
        if (!check(doc.contains("\"summary\":\"UserApi.get_user\""), 7))
            return 7;
        // 路径参数：段名 + 类型（integer / string）
        if (!check(doc.contains("\"name\":\"id\"") && doc.contains(
                       "\"in\":\"path\""), 23)) return 23;
        if (!check(doc.contains("\"type\":\"integer\""), 8)) return 8;
        if (!check(doc.contains("\"name\":\"field\""), 9)) return 9;
        if (!check(doc.contains("\"$ref\":\"#/components/schemas/CreateUser\""),
                   24)) return 24;
        if (!check(doc.contains("\"required\":[\"name\"]"), 25)) return 25;
        if (!check(doc.contains("\"minimum\":18") && doc.contains(
                       "\"maximum\":120"), 26)) return 26;
        if (!check(doc.contains("\"type\":\"array\""), 27)) return 27;
        if (!check(doc.contains("\"$ref\":\"#/components/schemas/Address\""),
                   28)) return 28;
        if (!check(!doc.contains("ProdApi") && !doc.contains("/prod-only"),
                   29)) return 29;                 // 非 dev bean 不进文档
    }

    // ── 3. 端点 bean：dev 门禁 ──────────────────────────────────────────
    {
        openapi::Endpoint ep;
        ep.set_document("{\"openapi\":\"3.0.3\"}", true);
        const Response ok = ep.doc();
        if (!check(ok.status == 200 && std::string_view(ok.body).starts_with(
                       "{\"openapi\""), 30)) return 30;
        ep.set_document("", false);                // 非 dev：文档清空
        if (!check(ep.doc().status == 404, 31)) return 31;
    }

    // ── 4. hook：从 context 生成并写入端点（dev 门禁联动）───────────────
    {
        // dev profile：hook 生成文档写入端点 → 200 + 全路由
        auto dev_cfg = config::properties::from_json(
            R"({"cboot":{"profiles":{"active":"dev"}}})");
        HookCtx dev_ctx(&dev_cfg);
        openapi::hook::instance<HookCtx> h(dev_ctx);
        auto& ep = dev_ctx.get<openapi::Endpoint>();
        const Response r = ep.doc();
        if (!check(r.status == 200 && std::string_view(r.body).contains(
                       "/users/{id}"), 40)) return 40;
    }
    {
        // 非 dev（无 profile）：hook 不生成 → 端点恒 404（对齐 /beans 门禁）
        HookCtx plain_ctx;
        openapi::hook::instance<HookCtx> h(plain_ctx);
        auto& ep = plain_ctx.get<openapi::Endpoint>();
        if (!check(ep.doc().status == 404, 41)) return 41;
    }

    // ── 5. 组件闭包：openapi_component 经 application 装配 ──────────────
    if (argc > 200) return OpenapiApp{}.run();

    std::println("OPENAPI SMOKE: PASS");
    return 0;
}
