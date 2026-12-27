#include "qjspp.hpp"

#include <atomic>
#include <cstdint>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <utility>
#include <vector>

namespace qjspp {

    namespace {
        std::atomic<JSClassID> g_native_fn_class_id{0};
        std::atomic<JSClassID> g_fn_meta_class_id{0};
    } // namespace

    std::string JsError::to_string() const {
        std::string result = message;
        if (!filename.empty() && line_number >= 0) {
            result += " (" + filename + ":" + std::to_string(line_number) + ")";
        }
        if (!stack.empty()) {
            result += "\nStack Trace:\n" + stack;
        }
        return result;
    }

    std::string QJSVersion::to_string() const {
        return std::to_string(major) + "." + std::to_string(minor) + "." + std::to_string(patch);
    }

    TypeErasedFn::~TypeErasedFn() {
        if (ptr && deleter) {
            deleter(ptr);
        }
    }

    namespace detail {

        JSClassID ensure_class_id(
            JSContext* ctx,
            JSClassID& class_id,
            const char* class_name,
            void (*finalizer)(JSRuntime*, JSValue)
        ) {
            JSRuntime* rt = JS_GetRuntime(ctx);
            if (class_id == 0) {
                JS_NewClassID(rt, &class_id);
            }
            if (!JS_IsRegisteredClass(rt, class_id)) {
                JSClassDef class_def{};
                class_def.class_name = class_name;
                class_def.finalizer = finalizer;
                JS_NewClass(rt, class_id, &class_def);
            }
            return class_id;
        }

        JSValue make_function_opaque_raw(
            JSContext* ctx,
            void* fn_ptr,
            void (*deleter)(void*)
        ) {
            if (!ctx || !fn_ptr) return JS_UNDEFINED;

            JSRuntime* rt = JS_GetRuntime(ctx);
            JSClassID class_id = g_fn_meta_class_id.load(std::memory_order_relaxed);

            if (class_id == 0) {
                JS_NewClassID(rt, &class_id);
                g_fn_meta_class_id.store(class_id, std::memory_order_relaxed);
            }

            if (!JS_IsRegisteredClass(rt, class_id)) {
                JSClassDef class_def{};
                class_def.class_name = "CppFunctionMetadata";
                class_def.finalizer = [](JSRuntime*, JSValue val) {
                    JSClassID current_id = g_fn_meta_class_id.load(std::memory_order_relaxed);
                    auto* wrapper = static_cast<TypeErasedFn*>(JS_GetOpaque(val, current_id));
                    delete wrapper;
                };
                JS_NewClass(rt, class_id, &class_def);
            }

            auto* wrapper = new TypeErasedFn{
                .ptr = fn_ptr,
                .deleter = deleter
            };

            JSValue opaque_val = JS_NewObjectClass(ctx, class_id);
            if (JS_IsException(opaque_val)) {
                delete wrapper;
                return JS_UNDEFINED;
            }

            JS_SetOpaque(opaque_val, wrapper);
            return opaque_val;
        }

        void* get_function_opaque_raw(JSValueConst val) {
            JSClassID id = g_fn_meta_class_id.load(std::memory_order_relaxed);
            if (id == 0) return nullptr;
            auto* wrapper = static_cast<TypeErasedFn*>(JS_GetOpaque(val, id));
            return wrapper ? wrapper->ptr : nullptr;
        }

        JSValue bind_c_function_data(
            JSContext* ctx,
            JSCFunctionData* trampoline,
            int length,
            void* fn_ptr,
            void (*deleter)(void*)
        ) {
            JSValue opaque_val = make_function_opaque_raw(ctx, fn_ptr, deleter);
            JSValue fn_val = JS_NewCFunctionData(ctx, trampoline, length, 0, 1, &opaque_val);
            JS_FreeValue(ctx, opaque_val);
            return fn_val;
        }

        void set_class_proto(JSContext* ctx, JSClassID class_id, JSValue proto_dup) {
            JS_SetClassProto(ctx, class_id, proto_dup);
        }

        JSValue make_constructor_function(
            JSContext* ctx,
            JSCFunctionData* ctor_trampoline,
            JSValue proto_raw,
            void* ctor_ptr,
            void (*ctor_deleter)(void*)
        ) {
            if (ctor_ptr) {
                JSValue ctor_val = bind_c_function_data(ctx, ctor_trampoline, 0, ctor_ptr, ctor_deleter);
                JS_SetConstructorBit(ctx, ctor_val, true);
                JS_SetConstructor(ctx, ctor_val, proto_raw);
                return ctor_val;
            }
            return JS_NewObject(ctx);
        }

        void attach_static_method(
            JSContext* ctx,
            JSValue ctor_val,
            std::string_view name,
            JSCFunctionData* trampoline,
            void* fn_ptr,
            void (*fn_deleter)(void*)
        ) {
            JSAtom atom = JS_NewAtomLen(ctx, name.data(), name.size());
            JSValue fn_val = bind_c_function_data(ctx, trampoline, 0, fn_ptr, fn_deleter);
            JS_SetProperty(ctx, ctor_val, atom, fn_val);
            JS_FreeAtom(ctx, atom);
        }

        void attach_instance_method(
            JSContext* ctx,
            JSValue proto_raw,
            std::string_view name,
            JSCFunctionData* trampoline,
            void* fn_ptr,
            void (*fn_deleter)(void*)
        ) {
            JSAtom atom = JS_NewAtomLen(ctx, name.data(), name.size());
            JSValue fn_val = bind_c_function_data(ctx, trampoline, 0, fn_ptr, fn_deleter);
            JS_SetProperty(ctx, proto_raw, atom, fn_val);
            JS_FreeAtom(ctx, atom);
        }

        void attach_property(
            JSContext* ctx,
            JSValue proto_raw,
            std::string_view name,
            JSCFunctionData* getter_trampoline,
            void* getter_ptr,
            void (*getter_deleter)(void*),
            JSCFunctionData* setter_trampoline,
            void* setter_ptr,
            void (*setter_deleter)(void*)
        ) {
            JSAtom atom = JS_NewAtomLen(ctx, name.data(), name.size());
            JSValue getter_val = JS_UNDEFINED;
            JSValue setter_val = JS_UNDEFINED;

            if (getter_trampoline && getter_ptr) {
                getter_val = bind_c_function_data(ctx, getter_trampoline, 0, getter_ptr, getter_deleter);
            }
            if (setter_trampoline && setter_ptr) {
                setter_val = bind_c_function_data(ctx, setter_trampoline, 1, setter_ptr, setter_deleter);
            }

            JS_DefinePropertyGetSet(
                ctx,
                proto_raw,
                atom,
                getter_val,
                setter_val,
                JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE
            );
            JS_FreeAtom(ctx, atom);
        }

    } // namespace detail

    // =========================================================================
    // Value
    // =========================================================================

    Value::Value(JSContext* ctx, JSValue val, bool dup) noexcept
        : ctx_(ctx), val_(val) {
        if (dup && ctx_ && !JS_IsUndefined(val_)) {
            JS_DupValue(ctx_, val_);
        }
    }

    Value::~Value() {
        free();
    }

    Value::Value(Value&& other) noexcept
        : ctx_(std::exchange(other.ctx_, nullptr)),
          val_(std::exchange(other.val_, JS_UNDEFINED)) {}

    Value& Value::operator=(Value&& other) noexcept {
        if (this != &other) {
            free();
            ctx_ = std::exchange(other.ctx_, nullptr);
            val_ = std::exchange(other.val_, JS_UNDEFINED);
        }
        return *this;
    }

    Value Value::clone() const {
        if (!ctx_) return {};
        return {ctx_, val_, true};
    }

    std::string Value::fetch_and_clear_exception() const {
        if (!ctx_) return "Unknown JS Exception (Null Context)";
        JSValue exc = JS_GetException(ctx_);
        Value exc_val(ctx_, exc, false);
        try {
            return exc_val.to_string();
        } catch (...) {
            return "Unknown Exception";
        }
    }

    Value Value::make_undefined(JSContext* ctx) { return {ctx, JS_UNDEFINED}; }
    Value Value::make_null(JSContext* ctx) { return {ctx, JS_NULL}; }
    Value Value::make_bool(JSContext* ctx, bool v) { return {ctx, JS_NewBool(ctx, v)}; }
    Value Value::make_int(JSContext* ctx, int32_t v) { return {ctx, JS_NewInt32(ctx, v)}; }
    Value Value::make_long(JSContext* ctx, int64_t v) { return {ctx, JS_NewInt64(ctx, v)}; }
    Value Value::make_double(JSContext* ctx, double v) { return {ctx, JS_NewFloat64(ctx, v)}; }
    Value Value::make_string(JSContext* ctx, std::string_view str) { return {ctx, JS_NewStringLen(ctx, str.data(), str.size())}; }
    Value Value::make_object(JSContext* ctx) { return {ctx, JS_NewObject(ctx)}; }
    Value Value::make_array(JSContext* ctx) { return {ctx, JS_NewArray(ctx)}; }

    Value Value::make_function(JSContext* ctx, NativeFunction func) {

        if (!ctx) return {};

        JSClassID class_id = g_native_fn_class_id.load(std::memory_order_relaxed);
        class_id = detail::ensure_class_id(
            ctx,
            class_id,
            "CppNativeFunction",
            [](JSRuntime*, JSValue val) {
                JSClassID id = g_native_fn_class_id.load(std::memory_order_relaxed);
                auto* fn = static_cast<NativeFunction*>(JS_GetOpaque(val, id));
                delete fn;
            }
        );
        g_native_fn_class_id.store(class_id, std::memory_order_relaxed);

        auto* fn_ptr = new NativeFunction(std::move(func));

        auto trampoline = [](JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv, int, JSValue* data) -> JSValue {
            JSClassID id = g_native_fn_class_id.load(std::memory_order_relaxed);
            auto* fn = static_cast<NativeFunction*>(JS_GetOpaque(data[0], id));
            if (!fn || !*fn) {
                return JS_ThrowTypeError(ctx, "Native function pointer is null or invalid");
            }

            try {
                CallContext args(ctx, this_val, argc, argv);
                Value result = (*fn)(args);
                return result.release();
            } catch (const std::exception& e) {
                return JS_ThrowTypeError(ctx, "%s", e.what());
            } catch (...) {
                return JS_ThrowTypeError(ctx, "Unknown exception in native callback");
            }
        };

        JSValue opaque_val = JS_NewObjectClass(ctx, class_id);
        JS_SetOpaque(opaque_val, fn_ptr);

        JSValue func_val = JS_NewCFunctionData(ctx, trampoline, 0, 0, 1, &opaque_val);
        JS_FreeValue(ctx, opaque_val);

        return {ctx, func_val, false};
    }

    bool Value::is_undefined() const noexcept { return JS_IsUndefined(val_); }
    bool Value::is_null() const noexcept { return JS_IsNull(val_); }
    bool Value::is_bool() const noexcept { return JS_IsBool(val_); }
    bool Value::is_number() const noexcept { return JS_IsNumber(val_); }
    bool Value::is_string() const noexcept { return JS_IsString(val_); }
    bool Value::is_object() const noexcept { return JS_IsObject(val_); }
    bool Value::is_exception() const noexcept { return JS_IsException(val_); }
    bool Value::is_function() const noexcept { return JS_IsFunction(ctx_, val_); }
    bool Value::is_array() const noexcept { return JS_IsArray(val_); }

    void Value::clear_exception() const noexcept {
        if (ctx_) {
            JSValue exc = JS_GetException(ctx_);
            JS_FreeValue(ctx_, exc);
        }
    }

    std::optional<bool> Value::as_bool() const noexcept {
        if (!ctx_ || is_undefined() || is_null()) return std::nullopt;
        return JS_ToBool(ctx_, val_) != 0;
    }

    std::optional<int32_t> Value::as_int() const noexcept {
        if (!ctx_ || is_undefined() || is_null()) return std::nullopt;
        int32_t res = 0;
        if (JS_ToInt32(ctx_, &res, val_) < 0) {
            clear_exception();
            return std::nullopt;
        }
        return res;
    }

    std::optional<int64_t> Value::as_long() const noexcept {
        if (!ctx_ || is_undefined() || is_null()) return std::nullopt;
        int64_t res = 0;
        if (JS_ToInt64(ctx_, &res, val_) < 0) {
            clear_exception();
            return std::nullopt;
        }
        return res;
    }

    std::optional<double> Value::as_double() const noexcept {
        if (!ctx_ || is_undefined() || is_null()) return std::nullopt;
        double res = 0.0;
        if (JS_ToFloat64(ctx_, &res, val_) < 0) {
            clear_exception();
            return std::nullopt;
        }
        return res;
    }

    std::optional<float> Value::as_float() const noexcept {
        if (auto d = as_double()) {
            return static_cast<float>(*d);
        }
        return std::nullopt;
    }

    std::optional<std::string> Value::as_string() const noexcept {
        if (!ctx_ || is_undefined() || is_null()) return std::nullopt;
        const char* str = JS_ToCString(ctx_, val_);
        if (!str) {
            clear_exception();
            return std::nullopt;
        }
        std::string result(str);
        JS_FreeCString(ctx_, str);
        return result;
    }

    std::optional<std::vector<Value>> Value::as_vector() const noexcept {
        if (!ctx_ || !is_array()) return std::nullopt;

        try {
            Value length_val = get("length");
            auto length = static_cast<uint32_t>(length_val.to_int(0));

            std::vector<Value> result;
            result.reserve(length);

            for (uint32_t i = 0; i < length; ++i) {
                result.push_back(get(i));
            }
            return result;
        } catch (...) {
            clear_exception();
            return std::nullopt;
        }
    }

    bool Value::has(std::string_view key) const {
        if (!ctx_ || !is_object()) return false;
        JSAtom atom = JS_NewAtomLen(ctx_, key.data(), key.size());
        int res = JS_HasProperty(ctx_, val_, atom);
        JS_FreeAtom(ctx_, atom);
        return res > 0;
    }

    Value Value::get(std::string_view key) const {
        if (!ctx_) throw std::runtime_error("Cannot get property: JSContext is null");
        JSAtom atom = JS_NewAtomLen(ctx_, key.data(), key.size());
        JSValue prop_raw = JS_GetProperty(ctx_, val_, atom);
        JS_FreeAtom(ctx_, atom);
        Value prop(ctx_, prop_raw, false);
        if (prop.is_exception()) throw std::runtime_error("JS Get Property Error: " + fetch_and_clear_exception());
        return prop;
    }

    Value Value::get(uint32_t index) const {
        if (!ctx_) throw std::runtime_error("Cannot get indexed property: JSContext is null");
        JSValue prop_raw = JS_GetPropertyUint32(ctx_, val_, index);
        Value prop(ctx_, prop_raw, false);
        if (prop.is_exception()) throw std::runtime_error("JS Get Index Error: " + fetch_and_clear_exception());
        return prop;
    }

    void Value::set(std::string_view key, const Value& val) {
        if (!ctx_) throw std::runtime_error("Cannot set property: JSContext is null");
        JSAtom atom = JS_NewAtomLen(ctx_, key.data(), key.size());
        Value val_copy = val.clone();
        int res = JS_SetProperty(ctx_, val_, atom, val_copy.release());
        JS_FreeAtom(ctx_, atom);
        if (res < 0) throw std::runtime_error("JS Set Property Error: " + fetch_and_clear_exception());
    }

    void Value::set(uint32_t index, const Value& val) {
        if (!ctx_) throw std::runtime_error("Cannot set indexed property: JSContext is null");
        Value val_copy = val.clone();
        int res = JS_SetPropertyUint32(ctx_, val_, index, val_copy.release());
        if (res < 0) throw std::runtime_error("JS Set Index Error: " + fetch_and_clear_exception());
    }

    Value Value::call(std::initializer_list<Value> args) const {
        Value undefined_this(ctx_, JS_UNDEFINED);
        return call_method(undefined_this, args);
    }

    Value Value::call_method(const Value& this_obj, std::initializer_list<Value> args) const {
        if (!ctx_) throw std::runtime_error("Cannot call function: JSContext is null");
        std::vector<JSValueConst> raw_args;
        raw_args.reserve(args.size());
        for (const auto& arg : args) raw_args.push_back(arg.raw());

        JSValue result_raw = JS_Call(ctx_, val_, this_obj.raw(), static_cast<int>(raw_args.size()), raw_args.data());
        Value result(ctx_, result_raw, false);
        if (result.is_exception()) throw std::runtime_error("JS Call Error: " + fetch_and_clear_exception());
        return result;
    }

    JSValue Value::release() noexcept {
        JSValue val = val_;
        val_ = JS_UNDEFINED;
        ctx_ = nullptr;
        return val;
    }

    void Value::free() noexcept {
        if (ctx_ && !JS_IsUndefined(val_)) {
            JS_FreeValue(ctx_, val_);
            val_ = JS_UNDEFINED;
        }
    }

    // =========================================================================
    // CallContext
    // =========================================================================

    Value CallContext::get_this() const {
        return {ctx_, this_val_, /*dup=*/true};
    }

    Value CallContext::operator[](size_t index) const {
        if (index >= args_.size()) {
            return Value::make_undefined(ctx_);
        }
        return {ctx_, args_[index], /*dup=*/true};
    }

    // =========================================================================
    // ModuleBuilder
    // =========================================================================

    void ModuleBuilder::export_value(std::string_view export_name, Value val) {
        exports_.emplace_back(std::string(export_name), std::move(val));
    }

    void ModuleBuilder::export_function(std::string_view export_name, NativeFunction func) {
        export_value(export_name, Value::make_function(ctx_, std::move(func)));
    }

    void ModuleBuilder::export_class(std::string_view export_name, Value val) {
        export_value(export_name, std::move(val));
    }

    struct ModuleInitContext {
        std::vector<std::pair<std::string, Value>> exports;
    };

    void ModuleBuilder::finalize() {
        if (!ctx_) return;

        auto init_ctx = std::make_unique<ModuleInitContext>();
        init_ctx->exports = std::move(exports_);

        JSModuleDef* mod = JS_NewCModule(
            ctx_,
            name_.c_str(),
            [](JSContext* ctx, JSModuleDef* m) -> int {
                JSValue meta = JS_GetImportMeta(ctx, m);
                JSValue ptr_val = JS_GetPropertyStr(ctx, meta, "_mod_ctx");

                int64_t raw_ptr = 0;
                if (JS_ToInt64(ctx, &raw_ptr, ptr_val) < 0 || raw_ptr == 0) {
                    JS_FreeValue(ctx, ptr_val);
                    JS_FreeValue(ctx, meta);
                    return -1;
                }

                auto* context_data = reinterpret_cast<ModuleInitContext*>(static_cast<intptr_t>(raw_ptr));
                JS_FreeValue(ctx, ptr_val);

                for (auto& [export_name, val] : context_data->exports) {
                    if (JS_SetModuleExport(ctx, m, export_name.c_str(), val.clone().release()) < 0) {
                        JS_FreeValue(ctx, meta);
                        delete context_data;
                        return -1;
                    }
                }

                JS_DeleteProperty(ctx, meta, JS_NewAtom(ctx, "_mod_ctx"), 0);
                JS_FreeValue(ctx, meta);
                delete context_data;
                return 0;
            }
        );

        if (!mod) return;

        for (const auto& [export_name, _] : init_ctx->exports) {
            if (JS_AddModuleExport(ctx_, mod, export_name.c_str()) < 0) return;
        }

        JSValue meta = JS_GetImportMeta(ctx_, mod);
        ModuleInitContext* raw_init_ctx = init_ctx.release();
        JS_SetPropertyStr(ctx_, meta, "_mod_ctx", JS_NewInt64(ctx_, reinterpret_cast<intptr_t>(raw_init_ctx)));
        JS_FreeValue(ctx_, meta);
    }

    // =========================================================================
    // Engine
    // =========================================================================

    Engine Engine::micro()  { return Engine(1 * 1024 * 1024,   256 * 1024); }
    Engine Engine::small()  { return Engine(8 * 1024 * 1024,   512 * 1024); }
    Engine Engine::medium() { return Engine(32 * 1024 * 1024,  1024 * 1024); }
    Engine Engine::large()  { return Engine(128 * 1024 * 1024, 2048 * 1024); }

    QJSVersion Engine::version() {
        return {QJS_VERSION_MAJOR, QJS_VERSION_MINOR, QJS_VERSION_PATCH};
    }

    static std::string read_file_content(const std::filesystem::path& filepath) {
        std::ifstream file(filepath, std::ios::in | std::ios::binary);
        if (!file.is_open()) {
            throw std::runtime_error("Failed to open file: " + filepath.string());
        }

        file.seekg(0, std::ios::end);
        const auto size = file.tellg();
        if (size < 0) {
            throw std::runtime_error("Failed to determine size of file: " + filepath.string());
        }
        file.seekg(0, std::ios::beg);

        std::string content;
        content.resize_and_overwrite(size, [&file](char* buf, size_t n) {
            file.read(buf, n);
            return file.gcount();
        });

        return content;
    }

    Engine::Engine() : Engine(0, 0) {}

    Engine::Engine(const size_t memory_limit, const size_t stack_size) {
        rt_ = JS_NewRuntime();
        if (!rt_) {
            throw std::runtime_error("Failed to create QuickJS Runtime");
        }

        if (memory_limit > 0) {
            JS_SetMemoryLimit(rt_, memory_limit);
        }
        if (stack_size > 0) {
            JS_SetMaxStackSize(rt_, stack_size);
        }

        ctx_ = JS_NewContext(rt_);
        if (!ctx_) {
            JS_FreeRuntime(rt_);
            rt_ = nullptr;
            throw std::runtime_error("Failed to create QuickJS Context");
        }
    }

    Engine::~Engine() {
        if (ctx_) {
            JS_FreeContext(ctx_);
            ctx_ = nullptr;
        }
        if (rt_) {
            JS_FreeRuntime(rt_);
            rt_ = nullptr;
        }
    }

    Engine::Engine(Engine&& other) noexcept
        : rt_(std::exchange(other.rt_, nullptr)),
          ctx_(std::exchange(other.ctx_, nullptr)) {}

    Engine& Engine::operator=(Engine&& other) noexcept {
        if (this != &other) {
            if (ctx_) JS_FreeContext(ctx_);
            if (rt_) JS_FreeRuntime(rt_);

            rt_ = std::exchange(other.rt_, nullptr);
            ctx_ = std::exchange(other.ctx_, nullptr);
        }
        return *this;
    }

    void Engine::gc() const {
        if (rt_) {
            JS_RunGC(rt_);
        }
    }

    std::string Engine::format_exception() const {
        return get_and_clear_exception().to_string();
    }

    void Engine::check_exception(const Value& val) const {
        if (val.is_exception()) {
            throw std::runtime_error(format_exception());
        }
    }

    JsError Engine::get_and_clear_exception() const {
        Value exception_val(ctx_, JS_GetException(ctx_), /*dup=*/false);

        JsError err;
        try {
            err.message = exception_val.to_string();
        } catch (...) {
            err.message = "Unknown JavaScript Error";
        }

        if (exception_val.is_object()) {
            if (exception_val.has("stack")) {
                try {
                    Value stack_val = exception_val.get("stack");
                    if (!stack_val.is_undefined() && !stack_val.is_null()) {
                        err.stack = stack_val.to_string();
                    }
                } catch (...) {}
            }

            if (exception_val.has("fileName")) {
                try {
                    Value file_val = exception_val.get("fileName");
                    if (file_val.is_string()) {
                        err.filename = file_val.to_string();
                    }
                } catch (...) {}
            }

            if (exception_val.has("lineNumber")) {
                try {
                    Value line_val = exception_val.get("lineNumber");
                    if (line_val.is_number()) {
                        err.line_number = line_val.to_int();
                    }
                } catch (...) {}
            }
        }

        return err;
    }

    std::expected<Value, JsError> Engine::eval(std::string_view code, const char* filename, int eval_flags) const {
        Value result(
            ctx_,
            JS_Eval(ctx_, code.data(), code.size(), filename, eval_flags),
            false
        );

        if (result.is_exception()) {
            return std::unexpected(get_and_clear_exception());
        }

        return result;
    }

    void Engine::exec(const std::string_view code, const char* filename, const int eval_flags) const {
        Value result(
            ctx_,
            JS_Eval(ctx_, code.data(), code.size(), filename, eval_flags),
            false
        );

        check_exception(result);
    }

    std::expected<Value, JsError> Engine::eval_file(const std::filesystem::path& filepath, const int eval_flags) const {
        try {
            const std::string code = read_file_content(filepath);
            return eval(code, filepath.string().c_str(), eval_flags);
        } catch (const std::exception& e) {
            JsError err;
            err.message = e.what();
            err.filename = filepath.string();
            return std::unexpected(err);
        }
    }

    void Engine::exec_file(const std::filesystem::path& filepath, const int eval_flags) const {
        const std::string code = read_file_content(filepath);
        exec(code, filepath.string().c_str(), eval_flags);
    }

    void Engine::exec_bytecode(const std::span<const uint8_t> bytes) const {
        if (bytes.empty()) return;
        auto obj = Value(ctx_, JS_ReadObject(ctx_, bytes.data(), bytes.size(), JS_READ_OBJ_BYTECODE));
        check_exception(obj);
        const auto result = Value(ctx_, JS_EvalFunction(ctx_, obj.release()));
        check_exception(result);
    }

}