#ifndef BIMPLE_H
#define BIMPLE_H

#include <string>
#include <utility>
#include <vector>
#include <memory>
#include <sstream>
#include <optional>
#include <cstdint>

#ifndef ASSERT_USE_MAGIC_ENUM
#define ASSERT_USE_MAGIC_ENUM
#endif
#include <assert.hpp>
#include <fmt/core.h>

#include "utils.h"

namespace bimple {
    enum class type_tag {
        integer,
        void_type,
        boolean,
        bitint,
        real,
        fixed_point,
        complex,
        enumeral,
        // opaque,
        pointer,
        // refernce,
        function,
        // method,
        // array,
        union_type,
        struct_type, // "Record type" in gcc
        vector_type,
        complex_type
    };

    template<typename Derived, typename Base>
    Derived* downcast(Base* base) {
        if(base->tag == Derived::struct_tag()) {
            return static_cast<Derived*>(base);
        } else {
            return nullptr;
        }
    }

    template<typename Derived, typename Base>
    const Derived* downcast(const Base* base) {
        if(base->tag == Derived::struct_tag()) {
            return static_cast<const Derived*>(base);
        } else {
            return nullptr;
        }
    }

    template<typename Derived, typename Base>
    Derived* downcast(std::unique_ptr<Base>& base) {
        if(base->tag == Derived::struct_tag()) {
            return static_cast<Derived*>(base.get());
        } else {
            return nullptr;
        }
    }

    template<typename Derived, typename Base>
    const Derived* downcast(const std::unique_ptr<Base>& base) {
        if(base->tag == Derived::struct_tag()) {
            return static_cast<const Derived*>(base.get());
        } else {
            return nullptr;
        }
    }

    struct type {
        type_tag tag;
        std::size_t size;
        // Size comes from TYPE_SIZE which is in bits. Assuming 8 bits per byte.
        type(type_tag tag, std::size_t size) : tag(tag), size(size / 8) {}
        bool operator==(const type& other) const;
        virtual std::string to_string() const = 0;
        friend std::ostream& operator<<(std::ostream& s, const type& t) {
            s<<t.to_string();
            return s;
        }
    };

    struct integer : public type {
        unsigned bits;
        bool is_unsigned;
        // 2026-12-25：C 的 _Bool 以及 GCC 最佳化器產生的 <unnamed-unsigned:1>
        // 這類布林型別。LLVM IR 以 i8 表示（與 clang ABI 一致），
        // 轉換進來時必須正規化成 0/1（`x != 0`）而不是截斷。
        bool is_boolean;
        // 2026-12-25：LTO 串流時可能遇到只宣告、未定義的 enum（例如函式型別
        // 的參數是指向不完整 enum 的指標）。LLVM opaque pointer 只需要 ptr，
        // 真要做為值使用時 codegen 會明確拒絕。
        bool incomplete;
        integer(unsigned bits, bool is_unsigned, std::size_t size, bool is_boolean = false,
                bool incomplete = false) :
            type(struct_tag(), size),
            bits(bits),
            is_unsigned(is_unsigned),
            is_boolean(is_boolean),
            incomplete(incomplete) {}
        std::string to_string() const override {
            return fmt::format(
                "{}{}int{}", incomplete ? "incomplete-" : "", is_unsigned ? "u" : "", bits
            );
        }
        bool operator==(const integer& other) const {
            if(incomplete || other.incomplete) {
                return incomplete == other.incomplete;
            }
            return bits == other.bits && is_unsigned == other.is_unsigned;
        }
        static constexpr type_tag struct_tag() {
            return type_tag::integer;
        }
    };

    struct void_type : public type {
        void_type() : type(struct_tag(), 0) {}
        std::string to_string() const override {
            return "void";
        }
        bool operator==(const void_type& other) const {
            return true;
        }
        static constexpr type_tag struct_tag() {
            return type_tag::void_type;
        }
    };

    struct boolean : public type {
        boolean(std::size_t size) : type(struct_tag(), size) {}
        std::string to_string() const override {
            return "bool";
        }
        bool operator==(const boolean& other) const {
            return true;
        }
        static constexpr type_tag struct_tag() {
            return type_tag::boolean;
        }
    };

    struct pointer : public type {
        std::unique_ptr<type> target_type;
        pointer(std::unique_ptr<type>&& target_type, std::size_t size) :
            type(struct_tag(), size),
            target_type(std::move(target_type)) {}
        std::string to_string() const override {
            return fmt::format("{}*", target_type->to_string());
        }
        bool operator==(const pointer& other) const {
            return *target_type == *other.target_type;
        }
        static constexpr type_tag struct_tag() {
            return type_tag::pointer;
        }
    };

    struct real : public type {
        unsigned bits;
        real(unsigned bits, std::size_t size) : type(struct_tag(), size), bits(bits) {}
        std::string to_string() const override {
            return fmt::format("f{}", bits);
        }
        bool operator==(const real& other) const {
            return true;
        }
        static constexpr type_tag struct_tag() {
            return type_tag::real;
        }
    };

    struct vector_type : public type {
        std::unique_ptr<type> element_type;
        unsigned length;
        vector_type(std::unique_ptr<type>&& element_type, unsigned length, std::size_t size) :
            type(struct_tag(), size),
            element_type(std::move(element_type)),
            length(length) {}
        std::string to_string() const override {
            return fmt::format("vec{}x{}", length, element_type->to_string());
        }
        bool operator==(const vector_type& other) const {
            return length == other.length && *element_type == *other.element_type;
        }
        static constexpr type_tag struct_tag() {
            return type_tag::vector_type;
        }
    };

    struct complex_type : public type {
        std::unique_ptr<type> element_type;
        bool imag_is_i1;
        complex_type(std::unique_ptr<type>&& element_type, bool imag_is_i1, std::size_t size) :
            type(struct_tag(), size),
            element_type(std::move(element_type)),
            imag_is_i1(imag_is_i1) {}
        std::string to_string() const override {
            return fmt::format("complex<{}>", element_type->to_string());
        }
        bool operator==(const complex_type& other) const {
            return *element_type == *other.element_type && imag_is_i1 == other.imag_is_i1;
        }
        static constexpr type_tag struct_tag() {
            return type_tag::complex_type;
        }
    };

    struct function_type : public type {
        std::unique_ptr<type> return_type;
        std::vector<std::unique_ptr<type>> args;
        bool varargs;
        function_type(
            std::unique_ptr<type>&& return_type,
            std::vector<std::unique_ptr<type>>&& args,
            bool varargs = false
        ) : type(struct_tag(), 0), return_type(std::move(return_type)), args(std::move(args)), varargs(varargs) {}
        std::string to_string() const override {
            return fmt::format(
                "(({}) -> {})",
                format_list(
                    args,
                    [] (const std::unique_ptr<type>& arg) {
                        return arg->to_string();
                    }
                ),
                return_type->to_string()
            );
        }
        bool operator==(const function_type& other) const {
            return true;
        }
        static constexpr type_tag struct_tag() {
            return type_tag::function;
        }
    };

    // 2026-12-25：struct／union 聚合型別。LLVM IR 以等大小的位元組陣列表示，
    // 欄位存取以位元組位移處理（不依賴 ABI 傳值）。
    struct aggregate : public type {
        bool is_union;
        // 2026-12-25：LTO 串流時，函式型別參數可能指向「尚未補完」的 struct／union
        // （TYPE_SIZE 為 NULL）。指標本身在 LLVM IR 就是 ptr，不需要 pointee 大小；
        // 真要做為值使用時 codegen 會明確拒絕。
        bool incomplete;
        aggregate(bool is_union, std::size_t size, bool incomplete = false) :
            type(struct_tag(), size),
            is_union(is_union),
            incomplete(incomplete) {}
        std::string to_string() const override {
            return fmt::format("{}{}byte{}{}", incomplete ? "incomplete-" : "", size, is_union ? "union" : "struct", "");
        }
        bool operator==(const aggregate& other) const {
            if(incomplete || other.incomplete) {
                return is_union == other.is_union;
            }
            return size == other.size && is_union == other.is_union;
        }
        static constexpr type_tag struct_tag() {
            return type_tag::struct_type;
        }
    };

    inline bool type::operator==(const type& other) const {
        if(tag != other.tag) {
            return false;
        }
        if(auto* self = downcast<integer>(this)) {
            return *self == *downcast<integer>(&other);
        } else if(auto* self = downcast<void_type>(this)) {
            return *self == *downcast<void_type>(&other);
        } else if(auto* self = downcast<boolean>(this)) {
            return *self == *downcast<boolean>(&other);
        } else if(auto* self = downcast<pointer>(this)) {
            return *self == *downcast<pointer>(&other);
        } else if(auto* self = downcast<real>(this)) {
            return *self == *downcast<real>(&other);
        } else if(auto* self = downcast<function_type>(this)) {
            return *self == *downcast<function_type>(&other);
        } else if(auto* self = downcast<aggregate>(this)) {
            return *self == *downcast<aggregate>(&other);
        } else if(auto* self = downcast<vector_type>(this)) {
            return *self == *downcast<vector_type>(&other);
        } else if(auto* self = downcast<complex_type>(this)) {
            return *self == *downcast<complex_type>(&other);
        } else {
            VERIFY(false, "Unhandled type", other.tag);
            __builtin_unreachable();
        }
    }

    enum class atom_tag {
        variable,
        addr_expr,
        local_addr,
        hard_register,
        pointer_offset,
        mem_ref,
        integer_constant,
        real_constant,
        bytes_constant,
        vector_constant,
        complex_constant,
        view_convert_expr,
        bit_field_ref
    };

    struct atom {
        atom_tag tag;
        std::unique_ptr<bimple::type> type;
        atom(atom_tag tag, std::unique_ptr<bimple::type>&& type) :
            tag(tag),
            type(std::move(type)) {}
        virtual std::string to_string(bool types = false) const = 0;
    };

    struct variable : public atom {
        std::string name;
        variable() : atom(struct_tag(), nullptr) {}
        variable(std::string&& name, std::unique_ptr<bimple::type>&& type) :
            atom(struct_tag(), std::move(type)),
            name(name) {}
        std::string to_string(bool types = false) const {
            if(types) {
                return fmt::format("{} [{}]", name, type->to_string());
            } else {
                return name;
            }
        }
        static constexpr atom_tag struct_tag() {
            return atom_tag::variable;
        }
    };

    // 2026-12-25：全域初始值內含符號位址（例如 struct file_operations 的
    // 函式指標、tracepoint 的 name 指標）時，記錄要重定位的位移與符號。
    struct global_reloc {
        uint64_t offset = 0;
        std::string symbol;
        int64_t addend = 0;
        bool is_function = false;
        // 2026-12-25：沒有符號的絕對常數初始值（例如指標欄位初始化成
        // 非零整數常數），codegen 會輸出 inttoptr 常數表示式。
        bool is_absolute = false;
        uint64_t absolute_value = 0;
        // 2026-12-25：標籤位址（&&label），例如 BPF 的 jumptable。
        // symbol 是所屬函式符號名稱，label_bb 是目標 basic block index；
        // codegen 會輸出 blockaddress(@symbol, %bb<label_bb>)。
        bool is_label = false;
        int label_bb = -1;
    };
    struct addr_expr : public atom {
        std::string name;
        // 2026-12-25：DECL_SECTION_NAME（__attribute__((section("...")))），
        // 例如核心的 .modinfo、.init.data、.data..percpu。
        std::string section;
        // 2026-12-25：標籤位址（函式內的 &&label）。
        bool is_label = false;
        int label_bb = -1;
        // 2026-12-25：ADDR_EXPR 也可能指全域/靜態變數（非函式）。
        bool is_variable = false;
        bool is_definition = false;
        // 2026-12-25：GCC symbol alias（例如同名的 local static const 被合併成
        // pirqmap.6 = alias pirqmap.5）。只引用名稱，不另外輸出 global 定義。
        bool is_alias = false;
        // 2026-12-25：DECL_PRESERVE_P（__attribute__((used))），LLVM IR 必須列進
        // @llvm.compiler.used，否則 GlobalDCE 會把只靠 used 保留的變數刪掉。
        bool is_used = false;
        bool has_initializer = false;
        bool is_array_storage = false;
        uint64_t initializer = 0;
        uint64_t storage_size = 0;
        uint64_t alignment = 0;
        // 2026-12-25：聚合型別（struct／union／陣列）的常量初始值，
        // 以目標位元組表示（little-endian）儲存。
        bool has_bytes_initializer = false;
        std::vector<uint8_t> initializer_bytes;
        std::vector<global_reloc> relocations;
        // 非位元組、非整數的純量初始值（例如浮點）之 LLVM 字面值。
        std::string initializer_text;
        addr_expr() : atom(struct_tag(), nullptr) {}
        addr_expr(std::string&& name, std::unique_ptr<bimple::type>&& type) :
            atom(struct_tag(), std::move(type)),
            name(name) {}
        std::string to_string(bool types = false) const {
            if(types) {
                return fmt::format("@{} [{}]", name, type->to_string());
            } else {
                return name;
            }
        }
        static constexpr atom_tag struct_tag() {
            return atom_tag::addr_expr;
        }
    };

    struct local_addr : public atom {
        std::string name;
        uint64_t storage_size = 0;
        local_addr() : atom(struct_tag(), nullptr) {}
        local_addr(std::string&& name, std::unique_ptr<bimple::type>&& type, uint64_t storage_size = 0) :
            atom(struct_tag(), std::move(type)),
            name(name),
            storage_size(storage_size) {}
        std::string to_string(bool types = false) const {
            if(types) {
                return fmt::format("&{} [{}]", name, type ? type->to_string() : std::string("?"));
            } else {
                return fmt::format("&{}", name);
            }
        }
        static constexpr atom_tag struct_tag() {
            return atom_tag::local_addr;
        }
    };

    // 2026-12-25：檔案範圍的硬體暫存器變數（例如核心的
    // `register unsigned long current_stack_pointer asm("rsp");`）。
    // 不能當成一般全域符號輸出，讀取時以 llvm.read_register 取得實際值。
    struct hard_register : public atom {
        std::string name;
        hard_register() : atom(struct_tag(), nullptr) {}
        hard_register(std::string&& name, std::unique_ptr<bimple::type>&& type) :
            atom(struct_tag(), std::move(type)),
            name(std::move(name)) {}
        std::string to_string(bool types = false) const {
            if(types) {
                return fmt::format("${} [{}]", name, type ? type->to_string() : std::string("?"));
            } else {
                return fmt::format("${}", name);
            }
        }
        static constexpr atom_tag struct_tag() {
            return atom_tag::hard_register;
        }
    };

    // 2026-12-25：位址運算（&arr[i] 等），對應 LLVM IR 的位元組 GEP。
    // offset 是元素索引（若 scale > 1 會先乘上 scale 得到位元組位移）。
    struct pointer_offset : public atom {
        std::unique_ptr<atom> base;
        std::unique_ptr<atom> offset;
        uint64_t scale = 1;
        pointer_offset() : atom(struct_tag(), nullptr) {}
        pointer_offset(
            std::unique_ptr<atom>&& base,
            std::unique_ptr<atom>&& offset,
            uint64_t scale,
            std::unique_ptr<bimple::type>&& type
        ) :
            atom(struct_tag(), std::move(type)),
            base(std::move(base)),
            offset(std::move(offset)),
            scale(scale) {}
        std::string to_string(bool types = false) const {
            if(types) {
                return fmt::format("({} + {}*{}) [{}]", base->to_string(), offset->to_string(), scale, type->to_string());
            } else {
                return fmt::format("({} + {}*{})", base->to_string(), offset->to_string(), scale);
            }
        }
        static constexpr atom_tag struct_tag() {
            return atom_tag::pointer_offset;
        }
    };

    struct mem_ref : public atom {
        std::unique_ptr<atom> base;
        std::unique_ptr<atom> offset;
        // 2026-12-25：TARGET_MEM_REF 可能帶 index*step（陣列索引），
        // 在 LLVM IR 由位元組 GEP 加總。
        std::unique_ptr<atom> index;
        std::unique_ptr<atom> step;
        std::unique_ptr<atom> index2;
        std::unique_ptr<atom> step2;
        // 2026-12-25：bitfield 存取（COMPONENT_REF 指向 bitfield）。
        // base 已包含 storage unit 的位址，storage_type 是承載單位型別，
        // bit_offset 是欄位在單位內的起始位元，bit_width 是欄位寬度。
        bool is_bitfield = false;
        uint64_t bit_offset = 0;
        uint64_t bit_width = 0;
        std::unique_ptr<bimple::type> storage_type;
        // 2026-12-25：volatile 存取（READ_ONCE／WRITE_ONCE 等）需輸出 volatile load／store。
        bool is_volatile = false;
        mem_ref() : atom(struct_tag(), nullptr) {}
        mem_ref(
            std::unique_ptr<atom>&& base,
            std::unique_ptr<atom>&& offset,
            std::unique_ptr<bimple::type>&& type,
            std::unique_ptr<atom>&& index = nullptr,
            std::unique_ptr<atom>&& step = nullptr,
            std::unique_ptr<atom>&& index2 = nullptr,
            std::unique_ptr<atom>&& step2 = nullptr,
            bool is_bitfield = false,
            uint64_t bit_offset = 0,
            uint64_t bit_width = 0,
            std::unique_ptr<bimple::type>&& storage_type = nullptr,
            bool is_volatile = false
        ) :
            atom(struct_tag(), std::move(type)),
            base(std::move(base)),
            offset(std::move(offset)),
            index(std::move(index)),
            step(std::move(step)),
            index2(std::move(index2)),
            step2(std::move(step2)),
            is_bitfield(is_bitfield),
            bit_offset(bit_offset),
            bit_width(bit_width),
            storage_type(std::move(storage_type)),
            is_volatile(is_volatile) {}

        std::string to_string(bool types = false) const {
            if(types) {
                return fmt::format("*({} + {}) [{}]", base->to_string(), offset->to_string(), type->to_string());
            } else {
                return fmt::format("*({} + {})", base->to_string(), offset->to_string());
            }
        }
        static constexpr atom_tag struct_tag() {
            return atom_tag::mem_ref;
        }
    };

    struct integer_constant : public atom {
        // 2026-12-25：原本 int 會截斷 64 位整數／指標常數，改成 uint64_t。
        uint64_t value;
        // 2026-12-25：超過 64 位元的常數（__int128）以十進位字串保存完整值。
        std::string wide_value;
        integer_constant() : atom(struct_tag(), nullptr) {}
        integer_constant(uint64_t value, std::unique_ptr<bimple::type>&& type) :
            atom(struct_tag(), std::move(type)),
            value(value) {}

        std::string to_string(bool types = false) const {
            std::string v = wide_value.empty() ? fmt::format("{}", value) : wide_value;
            if(types) {
                return fmt::format("{} [{}]", v, type->to_string());
            } else {
                return v;
            }
        }
        static constexpr atom_tag struct_tag() {
            return atom_tag::integer_constant;
        }
    };

    // 2026-12-25：聚合型別的常值初始化（CONSTRUCTOR／STRING_CST），以位元組表示。
    struct bytes_constant : public atom {
        std::vector<uint8_t> bytes;
        bytes_constant() : atom(struct_tag(), nullptr) {}
        bytes_constant(std::vector<uint8_t>&& bytes, std::unique_ptr<bimple::type>&& type) :
            atom(struct_tag(), std::move(type)),
            bytes(std::move(bytes)) {}

        std::string to_string(bool types = false) const {
            std::string out;
            for(uint8_t b : bytes) {
                out += fmt::format("{:02x}", b);
            }
            if(types) {
                return fmt::format("bytes({}) [{}]", out, type->to_string());
            }
            return fmt::format("bytes({})", out);
        }
        static constexpr atom_tag struct_tag() {
            return atom_tag::bytes_constant;
        }
    };
    struct vector_constant : public atom {
        std::vector<std::unique_ptr<atom>> elements;
        vector_constant() : atom(struct_tag(), nullptr) {}
        vector_constant(std::vector<std::unique_ptr<atom>>&& elements,
                         std::unique_ptr<bimple::type>&& type) :
            atom(struct_tag(), std::move(type)),
            elements(std::move(elements)) {}
        std::string to_string(bool types = false) const {
            std::string s = "<";
            for(size_t i = 0; i < elements.size(); i++) {
                if(i) s += ", ";
                s += elements[i]->to_string(types);
            }
            s += ">";
            return s;
        }
        static constexpr atom_tag struct_tag() {
            return atom_tag::vector_constant;
        }
    };

    struct real_constant : public atom {
        std::string value;
        real_constant() : atom(struct_tag(), nullptr) {}
        real_constant(std::string&& value, std::unique_ptr<bimple::type>&& type) :
            atom(struct_tag(), std::move(type)),
            value(value) {}

        std::string to_string(bool types = false) const {
            if(types) {
                return fmt::format("{} [{}]", value, type->to_string());
            } else {
                return value;
            }
        }
        static constexpr atom_tag struct_tag() {
            return atom_tag::real_constant;
        }
    };

    // 2026-12-25：COMPLEX_CST（例如 GCC 的 DIVMOD 最佳化在 PHI 中產生的
    // `__complex__ (16, 0)`）。以 { real, imag } 的常數值表示。
    struct complex_constant : public atom {
        std::unique_ptr<atom> real_part;
        std::unique_ptr<atom> imag_part;
        complex_constant() : atom(struct_tag(), nullptr) {}
        complex_constant(
            std::unique_ptr<atom>&& real_part,
            std::unique_ptr<atom>&& imag_part,
            std::unique_ptr<bimple::type>&& type
        ) :
            atom(struct_tag(), std::move(type)),
            real_part(std::move(real_part)),
            imag_part(std::move(imag_part)) {}

        std::string to_string(bool types = false) const {
            return fmt::format(
                "complex({}, {})",
                real_part->to_string(types),
                imag_part->to_string(types)
            );
        }
        static constexpr atom_tag struct_tag() {
            return atom_tag::complex_constant;
        }
    };

    // 2026-12-25：VIEW_CONVERT_EXPR（相同大小的位元重新解讀）出現在非指定位置
    // （例如呼叫參數 `__VIEW_CONVERT <union kid_t>(new->uid)`）。
    struct view_convert_expr : public atom {
        std::unique_ptr<atom> value;
        view_convert_expr() : atom(struct_tag(), nullptr) {}
        view_convert_expr(
            std::unique_ptr<atom>&& value,
            std::unique_ptr<bimple::type>&& target_type
        ) :
            atom(struct_tag(), std::move(target_type)),
            value(std::move(value)) {}
        std::string to_string(bool types = false) const override {
            return fmt::format("view_convert({})", value->to_string(types));
        }
        static constexpr atom_tag struct_tag() {
            return atom_tag::view_convert_expr;
        }
    };

    // 2026-12-25：BIT_FIELD_REF 出現在非指定位置（例如被包在 VIEW_CONVERT_EXPR
    // 或呼叫參數中）。保留來源、位移與寬度，由 codegen 在述句前擷取位元欄位。
    struct bit_field_ref : public atom {
        std::unique_ptr<atom> source;
        uint64_t bit_offset = 0;
        uint64_t bit_width = 0;
        bit_field_ref() : atom(struct_tag(), nullptr) {}
        bit_field_ref(
            std::unique_ptr<atom>&& source,
            uint64_t bit_offset,
            uint64_t bit_width,
            std::unique_ptr<bimple::type>&& type
        ) :
            atom(struct_tag(), std::move(type)),
            source(std::move(source)),
            bit_offset(bit_offset),
            bit_width(bit_width) {}
        std::string to_string(bool types = false) const override {
            return fmt::format(
                "bit_field_ref({}, {}, {})",
                source->to_string(types), bit_offset, bit_width
            );
        }
        static constexpr atom_tag struct_tag() {
            return atom_tag::bit_field_ref;
        }
    };

    struct phi {
        variable result;
        // 2026-12-25：PHI 的來源值可能是常數（例如迴圈的初始 0），改存 atom。
        std::vector<std::pair<int, std::unique_ptr<atom>>> values;

        std::string to_string(bool types = false) const {
            return fmt::format(
                "{} = phi({})",
                result.to_string(),
                format_list(
                    values,
                    [] (const std::pair<int, std::unique_ptr<atom>>& pair) {
                        return fmt::format("{} {}", pair.first, pair.second->to_string());
                    }
                )
            );
        }
    };

    enum class statement_tag {
        binary_assignment,
        ternary_assignment,
        unary_assignment,
        call,
        function_return,
        cond,
        switch_stmt,
        asm_stmt,
        indirect_goto
    };

    struct statement {
        statement_tag tag;
        statement(statement_tag tag) : tag(tag) {}
        virtual std::string to_string(bool types = false) const = 0;
    };

    struct assignment : public statement {
        std::unique_ptr<atom> lhs;
    protected:
        assignment(statement_tag tag, std::unique_ptr<atom>&& lhs) :
            statement(tag),
            lhs(std::move(lhs)) {}
    };

    enum class operators {
        mul,
        add,
        pointer_add,
        pointer_diff,
        sub,
        min,
        max,
        abs,
        add_overflow,
        sub_overflow,
        mul_overflow,
        realpart,
        imagpart,
        trunc_div,
        trunc_mod,
        rdiv,
        bit_and,
        bit_or,
        bit_xor,
        lshift,
        rshift,
        logical_and,
        logical_or,
        assign,
        lt,
        gt,
        lteq,
        gteq,
        eq,
        neq,
        mem_ref,
        bit_not,
        neg,
        view_convert,
        reduc_plus,
        // 2026-12-25：GCC 最佳化器常產生的額外 GIMPLE 運算。
        widen_mult,
        mult_highpart,
        rrotate,
        lrotate,
        absu,
        divmod,
        crc,
        bit_field_extract,
        sat_add,
        sat_sub,
        sat_trunc,
        clz,
        ctz,
        ffs,
        complex,
        uaddc,
        usubc,
        // 2026-12-25：動態堆疊配置（GCC 的 alloca／__builtin_alloca）。
        alloca,
        // 2026-12-25：GCC 的 .SPACESHIP（三向比較，回傳 -1／0／1，浮點 unordered 為 2）。
        spaceship,
        // 2026-12-26：GCC 的 VEC_PERM_EXPR（向量排列，對應 LLVM shufflevector）。
        vec_perm,
    };

    inline std::string to_string(operators op) {
        using enum operators;
        switch(op) {
            case assign:
                return "";
            case mul:
                return "*";
            case trunc_div:
            case rdiv:
                return "/";
            case trunc_mod:
                return "%";
            case bit_and:
                return "&";
            case bit_or:
                return "|";
            case bit_xor:
                return "^";
            case lshift:
                return "<<";
            case rshift:
                return ">>";
            case logical_and:
                return "&&";
            case logical_or:
                return "||";
            case add:
            case pointer_add:
                return "+";
            case sub:
            case pointer_diff:
                return "-";
            case min:
                return "min";
            case max:
                return "max";
            case abs:
                return "abs";
            case add_overflow:
                return "add_overflow";
            case sub_overflow:
                return "sub_overflow";
            case mul_overflow:
                return "mul_overflow";
            case realpart:
                return "realpart";
            case imagpart:
                return "imagpart";
            case lt:
                return "<";
            case gt:
                return ">";
            case lteq:
                return "<=";
            case gteq:
                return ">=";
            case eq:
                return "==";
            case neq:
                return "!=";
            case mem_ref:
                return "[mem_ref]";
            case bit_not:
                return "~";
            case neg:
                return "-";
            case view_convert:
                return "view_convert";
            case reduc_plus:
                return "reduc_plus";
            case widen_mult:
                return "widen_mult";
            case mult_highpart:
                return "mult_highpart";
            case rrotate:
                return "rrot";
            case lrotate:
                return "lrot";
            case absu:
                return "absu";
            case divmod:
                return "divmod";
            case crc:
                return "crc";
            case bit_field_extract:
                return "bit_field_extract";
            case sat_add:
                return "sat_add";
            case sat_sub:
                return "sat_sub";
            case sat_trunc:
                return "sat_trunc";
            case clz:
                return "clz";
            case ctz:
                return "ctz";
            case ffs:
                return "ffs";
            case complex:
                return "complex";
            case uaddc:
                return "uaddc";
            case usubc:
                return "usubc";
            case alloca:
                return "alloca";
            case spaceship:
                return "spaceship";
            case vec_perm:
                return "vec_perm";
            default:
                VERIFY(false, "Unhandled operator", op);
                __builtin_unreachable();
        }
    }

    struct binary_assignment : public assignment {
        std::unique_ptr<atom> rhs1;
        std::unique_ptr<atom> rhs2;
        operators op;
        bool is_unsigned = false;
        // 2026-12-25：.CRC 的 polynomial 常數與資料寬度（位元）。
        uint64_t aux_constant = 0;
        uint64_t aux_bits = 0;
        // 2026-12-25：.UADDC／.USUBC 的第三個運算元（carry／borrow in）。
        std::unique_ptr<atom> rhs3;
        binary_assignment(
            std::unique_ptr<atom>&& lhs,
            std::unique_ptr<atom>&& rhs1,
            std::unique_ptr<atom>&& rhs2,
            operators op,
            bool is_unsigned = false
        ) :
            assignment(struct_tag(), std::move(lhs)),
            rhs1(std::move(rhs1)),
            rhs2(std::move(rhs2)),
            op(op),
            is_unsigned(is_unsigned) {};

        std::string to_string(bool types = false) const override {
            return fmt::format(
                "{} = {} {} {}",
                lhs->to_string(types),
                rhs1->to_string(types),
                bimple::to_string(op),
                rhs2->to_string(types)
            );
        }
        static constexpr statement_tag struct_tag() {
            return statement_tag::binary_assignment;
        }
    };

    struct ternary_assignment : public assignment {
        std::unique_ptr<atom> cond;
        std::unique_ptr<atom> true_value;
        std::unique_ptr<atom> false_value;
        // cond 若是比較運算式，額外存右運算元與運算子。
        bool cond_is_comparison = false;
        operators cond_op = operators::eq;
        std::unique_ptr<atom> cond_rhs;
        // 2026-12-26：vec_perm 時 cond=true_value 是兩個輸入向量，
        // false_value 是遮罩向量（對應 VEC_PERM_EXPR 的三個運算元）。
        operators op = operators::assign;
        ternary_assignment(
            std::unique_ptr<atom>&& lhs,
            std::unique_ptr<atom>&& cond,
            std::unique_ptr<atom>&& true_value,
            std::unique_ptr<atom>&& false_value,
            operators op = operators::assign
        ) :
            assignment(struct_tag(), std::move(lhs)),
            cond(std::move(cond)),
            true_value(std::move(true_value)),
            false_value(std::move(false_value)),
            op(op) {};

        std::string to_string(bool types = false) const override {
            return fmt::format(
                "{} = {} ? {} : {}",
                lhs->to_string(types),
                cond->to_string(types),
                true_value->to_string(types),
                false_value->to_string(types)
            );
        }
        static constexpr statement_tag struct_tag() {
            return statement_tag::ternary_assignment;
        }
    };

    struct unary_assignment : public assignment {
        std::unique_ptr<atom> rhs;
        operators op;
        // 2026-12-25：BIT_FIELD_REF 於暫存值（非記憶體）上的抽取參數。
        uint64_t bit_offset = 0;
        uint64_t bit_width = 0;
        // 2026-12-25：.CLZ／.CTZ 的零值結果常數（可選的第二個參數）。
        uint64_t aux_constant = 0;
        bool has_aux_constant = false;
        unary_assignment(
            std::unique_ptr<atom>&& lhs,
            std::unique_ptr<atom>&& rhs,
            operators op
        ) :
            assignment(struct_tag(), std::move(lhs)),
            rhs(std::move(rhs)),
            op(op) {};

        std::string to_string(bool types = false) const override {
            return fmt::format(
                "{} = {}{}",
                lhs->to_string(types),
                bimple::to_string(op),
                rhs->to_string(types)
            );
        }
        static constexpr statement_tag struct_tag() {
            return statement_tag::unary_assignment;
        }
    };

    struct call : public statement {
        std::unique_ptr<atom> fn;
        std::unique_ptr<atom> lhs;
        std::vector<std::unique_ptr<atom>> args;

        call(
            std::unique_ptr<atom>&& fn,
            std::unique_ptr<atom>&& lhs,
            std::vector<std::unique_ptr<atom>>&& args
        ) :
            statement(struct_tag()),
            fn(std::move(fn)),
            lhs(std::move(lhs)),
            args(std::move(args)) {}

        std::string to_string(bool types = false) const override {
            std::ostringstream s;
            if(lhs) {
                s<<lhs->to_string(types)<<" = ";
            }
            s<<fn->to_string(types)<<"(";
            bool is_first = true;
            for(const auto& arg : args) {
                if(!is_first) {
                    s<<", ";
                }
                is_first = false;
                s<<arg->to_string();
            }
            s<<")";
            return std::move(s).str();
        }
        static constexpr statement_tag struct_tag() {
            return statement_tag::call;
        }
    };

    struct function_return : public statement {
        // 2026-12-25：原本只收 variable，return 常數（如 return 0）在 optimized
        // GIMPLE 會直接是 INTEGER_CST，導致 get_identifier_value 失敗。改存 atom。
        std::unique_ptr<atom> value;
        function_return() : statement(struct_tag()) {};
        function_return(std::unique_ptr<atom>&& value) :
                statement(struct_tag()),
                value(std::move(value)) {}

        std::string to_string(bool types = false) const override {
            if(value) {
                return fmt::format("return {}", value->to_string());
            } else {
                return "return";
            }
        }
        static constexpr statement_tag struct_tag() {
            return statement_tag::function_return;
        }
    };

    struct cond : public statement {
        std::unique_ptr<atom> lhs;
        std::unique_ptr<atom> rhs;
        operators op;
        cond(
            std::unique_ptr<atom>&& lhs,
            std::unique_ptr<atom>&& rhs,
            operators op
        ) :
            statement(struct_tag()),
            lhs(std::move(lhs)),
            rhs(std::move(rhs)),
            op(op) {}

        std::string to_string(bool types = false) const override {
            return fmt::format(
                "conditional branch {} {} {}",
                lhs->to_string(),
                bimple::to_string(op),
                rhs->to_string()
            );
        }
        static constexpr statement_tag struct_tag() {
            return statement_tag::cond;
        }
    };

    // 2026-12-25：GIMPLE_SWITCH。
    struct switch_stmt : public statement {
        std::unique_ptr<atom> index;
        std::vector<std::pair<std::vector<uint64_t>, int>> cases; // (值清單, 目標 bb)
        int default_target = 0;
        switch_stmt() : statement(struct_tag()) {}
        switch_stmt(
            std::unique_ptr<atom>&& index,
            std::vector<std::pair<std::vector<uint64_t>, int>>&& cases,
            int default_target
        ) :
            statement(struct_tag()),
            index(std::move(index)),
            cases(std::move(cases)),
            default_target(default_target) {}

        std::string to_string(bool types = false) const override {
            std::ostringstream s;
            s<<"switch "<<index->to_string()<<" default "<<default_target;
            for(const auto& [vals, target] : cases) {
                s<<" [";
                for(size_t i = 0; i < vals.size(); i++) {
                    if(i) s<<", ";
                    s<<vals[i];
                }
                s<<"] -> "<<target;
            }
            return std::move(s).str();
        }
        static constexpr statement_tag struct_tag() {
            return statement_tag::switch_stmt;
        }
    };

    // 2026-12-25：GIMPLE_GOTO 的 computed goto（goto *ptr），例如 BPF JIT 的
    // `goto *jumptable[...]`。target 是目標位址，targets 是函式內所有可跳往的
    // basic block index（LLVM indirectbr 需要列出所有可能目標）。
    struct indirect_goto : public statement {
        std::unique_ptr<atom> target;
        std::vector<int> targets;
        indirect_goto() : statement(struct_tag()) {}
        indirect_goto(std::unique_ptr<atom>&& target, std::vector<int>&& targets) :
            statement(struct_tag()),
            target(std::move(target)),
            targets(std::move(targets)) {}

        std::string to_string(bool types = false) const override {
            std::ostringstream s;
            s<<"goto *"<<target->to_string(types)<<" [";
            for(size_t i = 0; i < targets.size(); i++) {
                if(i) s<<", ";
                s<<"bb"<<targets[i];
            }
            s<<"]";
            return std::move(s).str();
        }
        static constexpr statement_tag struct_tag() {
            return statement_tag::indirect_goto;
        }
    };

    // 2026-12-25：GIMPLE_ASM。
    struct asm_operand {
        std::string name;
        std::string constraint;
        std::unique_ptr<atom> value;
    };
    struct asm_stmt : public statement {
        std::string template_str;
        std::vector<asm_operand> outputs;
        std::vector<asm_operand> inputs;
        std::vector<std::string> clobbers;
        bool is_volatile = false;
        bool is_goto = false;
        std::vector<int> label_targets;
        int fallthrough_target = -1;
        asm_stmt() : statement(struct_tag()) {}

        std::string to_string(bool types = false) const override {
            std::ostringstream s;
            s<<"asm "<<template_str;
            for(const auto& o : outputs) s<<" out("<<o.name<<":"<<o.constraint<<")="<<o.value->to_string();
            for(const auto& i : inputs) s<<" in("<<i.name<<":"<<i.constraint<<")="<<i.value->to_string();
            for(const auto& c : clobbers) s<<" clobber("<<c<<")";
            for(int t : label_targets) s<<" label(bb"<<t<<")";
            return std::move(s).str();
        }
        static constexpr statement_tag struct_tag() {
            return statement_tag::asm_stmt;
        }
    };

    struct basic_block {
        int index;
        std::vector<phi> phis;
        std::vector<std::unique_ptr<statement>> statements;
        // for fallthrough, successors.size() will be 1
        // for cond, successors[0] is true branch and successors[1] is false branch
        std::vector<int> successors;

        std::string to_string(bool types = false) const {
            std::ostringstream s;
            for(const auto& phi : phis) {
                s<<"    "<<phi.to_string(types)<<"\n";
            }
            for(const auto& statement : statements) {
                s<<"    "<<statement->to_string(types);
                if(&statement != &statements.back()) {
                    s<<"\n";
                }
            }
            return std::move(s).str();
        }
    };

    struct function {
        std::string identifier;
        // 2026-12-25：DECL_SECTION_NAME（例如 .init.text、.head.text）。
        std::string section;
        // 2026-12-25：DECL_PRESERVE_P（__attribute__((used))）。
        bool is_used = false;
        // 2026-12-25：__attribute__((nocf_check))（核心的 __noendbr），
        // 對應 LLVM IR 的 nocf_check 函式屬性，不插入 ENDBR。
        bool nocf_check = false;
        // 2026-12-25：每函式的 __attribute__((patchable_function_entry(N, M)))
        // （核心的 notrace 是 0,0）。-1 代表沿用命令列全域設定。
        // LLVM IR 的 patchable-function-entry 是 N-M（entry 後），
        // patchable-function-prefix 是 M（entry 前）。
        int patchable_function_entry = -1;
        int patchable_function_prefix = -1;
        // 2026-12-26：__attribute__((no_instrument_function))（核心 notrace），
        // 對應 LLVM IR 不加 fentry／mrecord-mcount。
        bool no_instrument_function = false;
        // 2026-12-26：__attribute__((no_stack_protector))（核心 __no_stack_protector）。
        bool no_stack_protector = false;
        // 2026-12-26：__attribute__((stack_protect))（GCC -fstack-protector-explicit）。
        bool stack_protect = false;
        // 2026-12-26：每函式的 LLVM target-features 屬性（例如 amdgpu display
        // 的 FPU 函式需要 +sse,+sse2,+x87，其餘核心程式碼維持無 SSE）。
        std::string target_features;
        std::vector<std::pair<std::string, std::unique_ptr<type>>> args;
        // 2026-12-25：可變參數函式（kernel 的 snprintf、sscanf、seq_buf_printf 等）。
        // LLVM IR 的函式定義必須帶 `...`，否則 llvm.va_start 會被驗證器拒絕。
        bool varargs = false;
        std::unique_ptr<type> return_type;
        // every bb's index in this vector should match it's index member
        std::vector<basic_block> basic_blocks;
        std::vector<int> topological;

        std::string to_string(bool types = false) const {
            std::ostringstream s;
            s<<"fn "<<identifier<<"("<<format_list(
                args,
                [] (const std::pair<std::string, std::unique_ptr<bimple::type>>& pair) {
                    return fmt::format("{}: {}", pair.first, pair.second->to_string());
                }
            );
            s<<"): "<<return_type->to_string()<<" {\n";
            for(const auto& bb : basic_blocks) {
                s<<bb.index<<":\n"<<bb.to_string(types)<<"\n";
            }
            s<<"}";
            return std::move(s).str();
        }
    };
}

#endif
