#pragma once

// pysdk_facade.hpp — mjt-py SDK v3 facade（契约：doc_ai/mjt-py-sdk-spec.md v3）。
//
// Ref=键：Python 侧只持 (handle, name/desc/uid) 纯值；每次调用本层按键重解析，
// 失效一律 StaleRefError（fail-closed，不静默、不复活）。会话缓存 / name↔URI
// 索引 / 指令 uid 映射 / 脏纪律全部本层自管——Python 零所有权、零对象图、零
// 引擎指针。
//
// 首语义（#962）：容器内同名类按 JVM first-wins 保留首条目，落选者记入
// duplicateUris_；唯一 winner（或被晋升者）可经类名寻址。
//
// RFC 0002 迁移批 B6：树缓存底座从 jbytecode tree 换 libjbc 会话
// （ClassSession/CodeUnit/CodeDom）。uid 纪律不变：每方法单调发号、跨结构
// 编辑稳定、remove 后进墓地解析即抛。指令 kind 常量沿用 ASM 系外显值
// （Python 面按值消费，见 insn_kind）。

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <jbc/jbc.hpp>
#include <jbc/analysis/frame.hpp>
#include <jbc/analysis/smt_build.hpp>

#include "libca/core/any.hpp"
#include "libca/str/utf8_string_arena.hpp"

#include "workspace/edit_support.hpp"
#include "workspace/workspace.hpp"
#include "mjbase/asm/remapper/member_remap_plan.hpp"
#include "mjbase/mapping/intermediate_mapping.hpp"
#include "mjbase/model/resource_container.hpp"
#include "mjbase/renamer/shadow_alias.hpp"

#include "pysdk_jar.hpp"

namespace mjt::pysdk {

/// v3 失效语义异常：键解析失败 / 结构歧义。pybind 注册为 KeyError 子类。
class StaleRefError : public std::runtime_error
{
public:
    using std::runtime_error::runtime_error;
};

/// 会话级分析库状态（pysdk_facade.cpp 内定义；pimpl 隐藏实现——临时目录 +
/// workspace 快照 + AnalysisDb 连接三件套）。lazily 建立：首次查询触发整库
/// 导入；结构变更 / 增量同步失败标 stale，下次查询全量重建。
class SessionAnalysisDb;

/// 指令 kind 外显常量（ASM 系编码，值进 Python 契约；facadeInsnKindName 同表）。
namespace insn_kind {
inline constexpr int kInsn            = 0;
inline constexpr int kInt             = 1;
inline constexpr int kVar             = 2;
inline constexpr int kType            = 3;
inline constexpr int kField           = 4;
inline constexpr int kMethod          = 5;
inline constexpr int kIndy            = 6;
inline constexpr int kJump            = 7;
inline constexpr int kLabel           = 8;
inline constexpr int kLdc             = 9;
inline constexpr int kIinc            = 10;
inline constexpr int kTableSwitch     = 11;
inline constexpr int kLookupSwitch    = 12;
inline constexpr int kMultiANewArray  = 13;
inline constexpr int kFrame           = 14;
inline constexpr int kLine            = 15;
}   // namespace insn_kind

/// uid → libjbc 身份的三类编址（按方法挂在 MethodUi）。
struct InsnAddr
{
    enum class Slot : ca::u8 { Insn, Label, Line };

    Slot             kind = Slot::Insn;
    jbc::ir::InsnId  insn;        ///< kind == Insn
    jbc::ir::LabelId label;       ///< kind == Label（Boundary 角色，emit_label 产物/导入异常表）
    ca::u32          linePc = 0;  ///< kind == Line：LNT 行旧布局 pc（只读投影）
    int              lineNo = 0;
};

/// 方法级 uid 状态（按需物化；随会话条目生灭）。
struct MethodUi
{
    bool    materialized = false;
    ca::u32 nextUid      = 1;

    std::unordered_map<ca::u32, InsnAddr> addrOf;   ///< uid → 身份（墓地保留映射）
    /// 混合序视图（label/line 与指令同列，物化期定序、编辑期增量维护）；
    /// 墓地不进序——remove 后 uid 解析即抛，序号立即回落。
    std::vector<ca::u32>                  order;
    std::unordered_map<ca::u32, ca::usize> rowOf;  ///< uid → order 下标（活序内）
    std::unordered_map<ca::u32, ca::u32>  uidOfInsnSlot;  ///< InsnId.slot → uid
    std::unordered_map<ca::u32, ca::u32>  uidOfLabelSlot; ///< LabelId.slot → uid
    /// LNT 行消费账（物化期把 startPc → 已投影行号扣掉，重复 pc 不重投影）。
    std::multimap<ca::u32, ca::usize>     pendingLines;
};

/// 类会话缓存条目。脏纪律：改动置位；write_back 清位；外部改字节 → 整条目作废。
/// MVP 不驱逐（会话内常驻，lazy 解析已收敛 open 成本）；脏会话永不参与驱逐。
struct TreeEntry
{
    std::shared_ptr<jbc::ir::ClassSession> session;
    bool                                   dirty = false;
    std::map<ca::u32, MethodUi>            uidStates;   ///< MethodId.slot → uid 态
};

/// 容器会话：v3 SDK 的一切 C++ 侧状态归此，Python 只见句柄与键。
class FacadeSession
{
public:
    ca::u64     handle = 0;
    std::string sourcePath;
    std::shared_ptr<ca::str::Utf8StringArena> arena =
        std::make_shared<ca::str::Utf8StringArena>();
    /// 会话级工作区（W4 统一：容器持有换 WorkspaceBase——open 后
    /// workingContainer() 即会话容器本体，读写面经 facadeContainer()）。
    mjt::workspace::WorkspaceBase ws;

    /// name↔URI 索引（first-wins，#962；导入/add/load/remove 时维护）。
    std::map<std::string, std::string> nameToUri;
    /// first-wins 落选者（internal name → 落选 URI，保序；winner 移除时按序晋升）。
    std::multimap<std::string, std::string> duplicateUris;

    /// 会话缓存（lazy：首次树操作时解析；uid 映射随条目生灭）。
    std::map<std::string, TreeEntry> trees;

    /// 管线 tail 产物位（L5 报告等位物；值拷贝视图）。
    std::shared_ptr<PyRunStats> lastStats;
    std::string                 lastPipeline;

    /// rename 会话 token（单活动；rename_begin 重置；commit/dump 后保持至下次 begin）。
    struct RenameToken
    {
        mjbase::asm_remapper::MemberRemapPlan plan;
        std::shared_ptr<mjbase::mapping::IntermediateMapping> mapping;
    };
    std::optional<RenameToken> renameToken;

    /// 类改名 → 条目 URI 迁移挂账（oldUri → newUri）。rename_class 只改树与索引；
    /// 条目搬移在 write_back/flush/save/export/sync_entries 边界统一落账
    /// （G2 复现盘：不落账 = export 静默丢改名，flush 后 = entry↔this_class 失配）。
    std::map<std::string, std::string> pendingEntryRenames;

    /// shadow 显示层表（#1072/#1156：真名→仅显示层名字；永不写回字节码）。
    /// shadow_generate/shadow_load 填充，shadow_dump/shadow_entries 消费。
    std::shared_ptr<mjbase::renamer::ShadowAliasTable> shadowTable;

    /// 会话级分析库（查询面底座；lazily 建立，unique_ptr 隐藏实现——析构须
    /// 在实现可见处完成，Windows 下开着 sqlite 句柄删不掉 .mjdb）。
    std::unique_ptr<SessionAnalysisDb> analysisDb;

    /// 析构（unique_ptr<SessionAnalysisDb> 不完整类型的防线：实现随
    /// pysdk_facade.cpp 落位）。
    ~FacadeSession();

    /// 出生即空容器会话（new_container 契约：不开源文件、纯 add_entry 填充
    /// ——ws.openEmpty() 建立 loaded 空态；后续 import_jar 的 ws.open 带全套
    /// 重置原样接管）。
    FacadeSession();

    /// 全会话缓存作废（管线直驱容器字节 / rename 提交后调用；lazy 下零成本）。
    void clearTrees() { trees.clear(); }

    /// 重建 name↔URI 索引（导入后调用；头解析对名，first-wins 记落选者）。
    void rebuildIndex();
};

/// 会话注册表：句柄 → 会话；close 后句柄解析即 StaleRefError。
class FacadeRegistry
{
public:
    static FacadeRegistry& instance();

    /// 新建会话（openJar 异常时调用方须 close 回滚）。
    FacadeSession& create();
    /// 解析句柄；未知/已 close → StaleRefError。
    FacadeSession&       get(ca::u64 handle);
    const FacadeSession& get(ca::u64 handle) const;
    void                 close(ca::u64 handle);
    ca::usize            size() const { return sessions_.size(); }

private:
    std::map<ca::u64, std::unique_ptr<FacadeSession>> sessions_;
    ca::u64 next_ = 1;
};

// ── 会话级操作（B1：容器/条目面） ─────────────────────────────────────────

/// 会话容器本体（WorkspaceBase 工作副本；未 open → StaleRefError）。
/// W4 迁移期：读面一律经此；写面自 W4b 起逐族收敛 applyEdit 单入口。
mjbase::model::ResourceContainer&       facadeContainer(FacadeSession& s);
const mjbase::model::ResourceContainer& facadeContainer(const FacadeSession& s);

/// 从 jar 导入全部资源 + 重建索引（open_jar 的实质）。
void facadeImportJar(FacadeSession& session, const std::string& path);

/// 条目清单（全部资源，含非类）：(uri, 类型名) 序对。
std::vector<std::pair<std::string, std::string>> facadeListEntries(const FacadeSession& s);

/// 条目原始字节（Class/Unknown/Manifest 均可读；Manifest 序列化现值）。
std::vector<ca::u8> facadeGetEntryBytes(const FacadeSession& s, const std::string& uri);

/// 条目字节替换（Class→作废缓存树；Manifest→fromBytes 重析；Unknown→直换）。
void facadeSetEntryBytes(FacadeSession& s, const std::string& uri, std::vector<ca::u8> bytes);

/// 新增条目：URI 已存在 → StaleRefError；类字节自动进索引（first-wins 记落选）。
void facadeAddEntry(FacadeSession& s, const std::string& uri, std::vector<ca::u8> bytes);

/// 删除条目 + 索引/树缓存清理（winner 移除时晋升落选者）。
void facadeRemoveEntry(FacadeSession& s, const std::string& uri);

/// 磁盘 loose .class 入容器；URI 默认 = 文件名；冲突默认抛错（replace=true 覆盖）。
void facadeLoadClassFile(FacadeSession& s, const std::string& path,
                         std::optional<std::string> uri, bool replace);

/// 已解析类名（升序，= 索引键序）。
std::vector<std::string> facadeClassNames(const FacadeSession& s);

/// 类名 → URI（索引反查；未索引 → StaleRefError）。
std::string facadeClassUri(const FacadeSession& s, const std::string& name);

/// first-wins 落选类名清单（升序）。
std::vector<std::string> facadeDuplicateNames(const FacadeSession& s);

/// 重名类歧义异常文案单一来源（#72）：内部名 + 全部候选 URI（winner + 落选
/// 者，索引序）+ 决策建议（排除多余条目或按显式条目 URI 寻址）。四个重名
/// 抛点（class_bytes/set_class_bytes/树解析/jasm）共用，报错即指路，不再
/// 「单条歧义异常逐条猜 URI」。
std::string facadeAmbiguousDuplicateMessage(const FacadeSession& s, const std::string& name);

/// 类字节（索引 O(1) 直取，不建树）。
std::vector<ca::u8> facadeClassBytes(const FacadeSession& s, const std::string& name);

/// 类字节写回/新增（不存在则新增条目 URI=name+".class"）；覆盖时作废缓存树。
void facadeSetClassBytes(FacadeSession& s, const std::string& name, std::vector<ca::u8> bytes);

/// 导出 jar（uris 空=全量；非空=子集，Class/Manifest/Unknown 深拷贝入临时容器）。
/// 两阶段落盘（暂存 + rename；PyJar::save 同款纪律）。
void facadeExportJar(FacadeSession& s, const std::string& path,
                     const std::vector<std::string>& uris);

/// 单类导出：脏树先 write_back 再落盘为 .class 文件。
void facadeExportClass(FacadeSession& s, const std::string& name, const std::string& path);

// ── 工具（pysdk_jar 共用；B1 起由 facade 侧持有） ─────────────────────────

/// class 字节头解析对名（不建树；失败 → nullopt）。
std::optional<std::string> facadeProbeClassName(const std::vector<ca::u8>& bytes);

/// 指令 kind 名（insn_kind 常量 → 助记串）。
const char* facadeInsnKindName(int kind);

/// 字符串 ldc 载荷收进会话 arena → Any（绑定层临时 std::string 的悬垂视图
/// 防线：Any 存 Utf8StringRef 视图，必须指向会话寿命的存储）。
ca::core::Any facadeInternedStr(FacadeSession& s, const std::string& v);

/// 标准 JVM opcode 助记名（索引=opcode 值，规范序 0..201；越界返回 "?"）。
const char* facadeOpcodeName(int op);

/// 指令呈现助记名：专用局部变量码（iload_0 族）归一为基名，其余同
/// facadeOpcodeName（detail 出口单口径）。
const char* facadeInsnMnemonic(int op);

// ── 树面（B2，契约 §2.2-2.6）─────────────────────────────────────────────
// 键口径：cref=(句柄, internal name)、mref/fref=(句柄, cls, name, desc)——
// 元组由绑定层拼装，facade 直言普通参数。所有树操作 lazy 解析（首触即建缓存），
// 改动一律标脏；冲突（键已占用）与失效（键解析不出）同走 StaleRefError。

struct ClassInfo
{
    std::string              name, superName;
    int                      access = 0, version = 0;
    std::vector<std::string> interfaces;
};

/// 方法/字段信息（字段用 name/desc/access，其余空 0）。
struct MemberInfo
{
    std::string              name, desc;
    int                      access = 0;
    int                      maxStack = 0, maxLocals = 0;
    std::vector<std::string> exceptions;
};

// ── 读 ──

/// 附着解析（幂等；不存在/解析失败/索引名不符 fail-closed）。
void facadeParseClass(FacadeSession& s, const std::string& name);

ClassInfo facadeClassInfo(FacadeSession& s, const std::string& name);

/// (name, desc, access) 列表；methods=true 方法 / false 字段。
std::vector<std::tuple<std::string, std::string, int>> facadeMembers(FacadeSession& s,
                                                                     const std::string& name,
                                                                     bool methods);

MemberInfo facadeMethodInfo(FacadeSession& s, const std::string& cls, const std::string& name,
                            const std::string& desc);
MemberInfo facadeFieldInfo(FacadeSession& s, const std::string& cls, const std::string& name,
                           const std::string& desc);

// ── 写（类） ──

void facadeClassSetSuper(FacadeSession& s, const std::string& name, const std::string& super);
void facadeClassSetAccess(FacadeSession& s, const std::string& name, int access);
void facadeClassSetVersion(FacadeSession& s, const std::string& name, int version);
void facadeClassSetInterfaces(FacadeSession& s, const std::string& name,
                              const std::vector<std::string>& interfaces);
/// 类改名 + 索引迁移；返回新名（=新键）。只改类自身身份，引用重写走 rename token 面。
std::string facadeRenameClass(FacadeSession& s, const std::string& oldName,
                              const std::string& newName);

// ── 写（方法/字段） ──

/// 改名族返回新键的键段（绑定层拼装新 mref/fref；旧键后续解析 fail-closed）。
std::string facadeRenameMethod(FacadeSession& s, const std::string& cls, const std::string& name,
                               const std::string& desc, const std::string& newName);
std::string facadeRenameField(FacadeSession& s, const std::string& cls, const std::string& name,
                              const std::string& desc, const std::string& newName);
void        facadeMethodSetDesc(FacadeSession& s, const std::string& cls, const std::string& name,
                                const std::string& desc, const std::string& newDesc);
void        facadeMethodSetAccess(FacadeSession& s, const std::string& cls,
                                  const std::string& name, const std::string& desc, int access);
void        facadeMethodSetMaxStack(FacadeSession& s, const std::string& cls,
                                    const std::string& name, const std::string& desc, int v);
void        facadeMethodSetMaxLocals(FacadeSession& s, const std::string& cls,
                                     const std::string& name, const std::string& desc, int v);
void        facadeMethodSetExceptions(FacadeSession& s, const std::string& cls,
                                      const std::string& name, const std::string& desc,
                                      const std::vector<std::string>& exceptions);
void        facadeFieldSetAccess(FacadeSession& s, const std::string& cls, const std::string& name,
                                 const std::string& desc, int access);

/// 新增成员（libjbc addMethod/addField 挂入；CP 与身份簿记会话自管）；键冲突
/// → StaleRefError。
std::string facadeAddMethod(FacadeSession& s, const std::string& cls, const std::string& name,
                            const std::string& desc, int access, int maxStack, int maxLocals);
std::string facadeAddField(FacadeSession& s, const std::string& cls, const std::string& name,
                           const std::string& desc, int access);
void        facadeRemoveMethod(FacadeSession& s, const std::string& cls, const std::string& name,
                               const std::string& desc);
void        facadeRemoveField(FacadeSession& s, const std::string& cls, const std::string& name,
                              const std::string& desc);

// ── 指令面（uid 跨结构编辑稳定；remove 后进墓地解析即抛） ──

struct InsnBrief
{
    ca::u32 uid = 0;
    int     opcode = 0, kind = 0;
};

struct InsnDetail
{
    ca::u32 uid = 0;
    int     opcode = 0, kind = 0;
    int     var = 0, incr = 0, operand = 0, dims = 0, line = 0;
    std::string desc, owner, name;
    bool        itf = false;
    /// ldc 载荷判别：0=无 1=str 2=int 3=i64 4/5=float/double。
    int         cstTag = 0;
    std::string cstStr;
    ca::i64     cstInt = 0;
    double      cstFloat = 0;
    /// 跳转/switch 目标（label → 其 uid）。
    ca::u32              targetUid = 0, defaultUid = 0;
    int                  switchMin = 0, switchMax = 0;
    std::vector<ca::u32> targetUids;
    std::vector<int>     switchKeys;
};

ca::u32 facadeInsnCount(FacadeSession& s, const std::string& cls, const std::string& name,
                        const std::string& desc);
std::vector<InsnBrief> facadeInsns(FacadeSession& s, const std::string& cls,
                                   const std::string& name, const std::string& desc);
InsnDetail             facadeInsnDetail(FacadeSession& s, const std::string& cls,
                                        const std::string& name, const std::string& desc,
                                        ca::u32 uid);
/// 诊断用 O(n) 位次（非键）。
ca::u32 facadeInsnIndex(FacadeSession& s, const std::string& cls, const std::string& name,
                        const std::string& desc, ca::u32 uid);
std::optional<ca::u32> facadeFirstInsn(FacadeSession& s, const std::string& cls,
                                       const std::string& name, const std::string& desc);
std::optional<ca::u32> facadeLastInsn(FacadeSession& s, const std::string& cls,
                                      const std::string& name, const std::string& desc);
std::optional<ca::u32> facadeNextInsn(FacadeSession& s, const std::string& cls,
                                      const std::string& name, const std::string& desc,
                                      ca::u32 uid);
std::optional<ca::u32> facadePrevInsn(FacadeSession& s, const std::string& cls,
                                      const std::string& name, const std::string& desc,
                                      ca::u32 uid);

void facadeInsnSetOpcode(FacadeSession& s, const std::string& cls, const std::string& name,
                         const std::string& desc, ca::u32 uid, int op);
void facadeInsnSetVar(FacadeSession& s, const std::string& cls, const std::string& name,
                      const std::string& desc, ca::u32 uid, int var);
void facadeInsnSetIncr(FacadeSession& s, const std::string& cls, const std::string& name,
                       const std::string& desc, ca::u32 uid, int incr);
void facadeInsnSetOperand(FacadeSession& s, const std::string& cls, const std::string& name,
                          const std::string& desc, ca::u32 uid, int operand);
void facadeInsnSetDesc(FacadeSession& s, const std::string& cls, const std::string& name,
                       const std::string& desc, ca::u32 uid, const std::string& typeDesc);
void facadeInsnSetFieldRef(FacadeSession& s, const std::string& cls, const std::string& name,
                           const std::string& desc, ca::u32 uid, const std::string& owner,
                           const std::string& refName, const std::string& refDesc);
void facadeInsnSetMethodRef(FacadeSession& s, const std::string& cls, const std::string& name,
                            const std::string& desc, ca::u32 uid, const std::string& owner,
                            const std::string& refName, const std::string& refDesc, bool itf);
void facadeInsnSetCst(FacadeSession& s, const std::string& cls, const std::string& name,
                      const std::string& desc, ca::u32 uid, ca::core::Any value);
void facadeInsnSetTarget(FacadeSession& s, const std::string& cls, const std::string& name,
                         const std::string& desc, ca::u32 uid, ca::u32 targetUid);

/// 发指令：pos=nullopt 尾插，pos=uid 插其前；返回新 uid。
ca::u32 facadeEmitInsn(FacadeSession& s, const std::string& cls, const std::string& name,
                       const std::string& desc, int op, std::optional<ca::u32> pos);
ca::u32 facadeEmitVar(FacadeSession& s, const std::string& cls, const std::string& name,
                      const std::string& desc, int op, int var, std::optional<ca::u32> pos);
ca::u32 facadeEmitIinc(FacadeSession& s, const std::string& cls, const std::string& name,
                       const std::string& desc, int var, int incr, std::optional<ca::u32> pos);
ca::u32 facadeEmitType(FacadeSession& s, const std::string& cls, const std::string& name,
                       const std::string& desc, int op, const std::string& typeDesc,
                       std::optional<ca::u32> pos);
ca::u32 facadeEmitField(FacadeSession& s, const std::string& cls, const std::string& name,
                        const std::string& desc, int op, const std::string& owner,
                        const std::string& refName, const std::string& refDesc,
                        std::optional<ca::u32> pos);
ca::u32 facadeEmitMethodCall(FacadeSession& s, const std::string& cls, const std::string& name,
                             const std::string& desc, int op, const std::string& owner,
                             const std::string& refName, const std::string& refDesc, bool itf,
                             std::optional<ca::u32> pos);
ca::u32 facadeEmitLdc(FacadeSession& s, const std::string& cls, const std::string& name,
                      const std::string& desc, ca::core::Any value, std::optional<ca::u32> pos);
ca::u32 facadeEmitJump(FacadeSession& s, const std::string& cls, const std::string& name,
                       const std::string& desc, int op, ca::u32 targetUid,
                       std::optional<ca::u32> pos);
/// 发 TABLESWITCH：min..max 逐个对应 targets（targets.size() == max-min+1，结构性
/// 校验 fail-closed）；default_uid 与 targets 均为既有 label uid（emit_jump 同款
/// 语义）。pos=None 尾插 / pos=uid 插其前；返回 switch 自身的新 uid。
ca::u32 facadeEmitTableSwitch(FacadeSession& s, const std::string& cls, const std::string& name,
                              const std::string& desc, int min, int max, ca::u32 defaultUid,
                              const std::vector<ca::u32>& targetUids, std::optional<ca::u32> pos);
/// 发 LOOKUPSWITCH：keys 与 targets 成对（size 相等）且 keys 须严格升序
/// （JVM 查找表序，乱序写出的类真机验证必炸——fail-closed）；default_uid 与
/// targets 均为既有 label uid。pos 同 emit 族；返回 switch 自身的新 uid。
ca::u32 facadeEmitLookupSwitch(FacadeSession& s, const std::string& cls, const std::string& name,
                               const std::string& desc, const std::vector<int>& keys,
                               ca::u32 defaultUid, const std::vector<ca::u32>& targetUids,
                               std::optional<ca::u32> pos);
/// 建标签（Boundary 角色，锚在前置边界/方法末尾）；返回其 uid。
ca::u32 facadeEmitLabel(FacadeSession& s, const std::string& cls, const std::string& name,
                        const std::string& desc, std::optional<ca::u32> pos);
/// 摘链进墓地（uid 保留映射，后续解析抛 "insn removed"）。
void facadeRemoveInsn(FacadeSession& s, const std::string& cls, const std::string& name,
                      const std::string& desc, ca::u32 uid);

// ── 异常表 ──

std::vector<std::tuple<ca::u32, ca::u32, ca::u32, std::string>> facadeTryCatches(
    FacadeSession& s, const std::string& cls, const std::string& name, const std::string& desc);
/// 三 uid 均须为 label 节点。
void facadeAddTryCatch(FacadeSession& s, const std::string& cls, const std::string& name,
                       const std::string& desc, ca::u32 startUid, ca::u32 endUid,
                       ca::u32 handlerUid, const std::string& catchType);
void facadeRemoveTryCatch(FacadeSession& s, const std::string& cls, const std::string& name,
                          const std::string& desc, ca::usize rowIndex);

// ── 写回/落盘（脏纪律） ──

/// 单类 会话→字节 + 清脏；compute_frames=true 时 Strict 帧重算 + SMT 再生
///（失败即抛；v<49 无 SMT 定义跳过）。
void facadeWriteBack(FacadeSession& s, const std::string& name, bool computeFrames);

/// 全脏树写回；返回写出的类名（升序）。
std::vector<std::string> facadeFlush(FacadeSession& s, bool computeFrames);

/// flush 全脏 + 两阶段落盘；未解析/未脏类字节原样导出（零成本）。
void facadeSave(FacadeSession& s, const std::string& path, bool computeFrames);

// ── rename token 面（契约 §2.7；单活动 token，rename_begin 重置） ─────────

/// 重置 rename 会话（收计划前调用）。
void facadeRenameBegin(FacadeSession& s);
/// 类改名入计划（收 internal name；v2 PyRenameEngine 同款语义——引用完整性
/// 由 remapper 在 commit 时保证）。
void facadeTokenRenameClass(FacadeSession& s, const std::string& oldName,
                            const std::string& newName);
void facadeTokenRenameMethod(FacadeSession& s, const std::string& owner, const std::string& name,
                             const std::string& desc, const std::string& newName);
void facadeTokenRenameField(FacadeSession& s, const std::string& owner, const std::string& name,
                            const std::string& desc, const std::string& newName);
/// 应用计划到容器（字节码面恒开；reflection/annotations/signatures/resources
/// 可选，resources 默认开——条目 URI 迁移与 MANIFEST/services 重写同属一次
/// 语义改名，默认关闭会让导出 jar 新类挂旧 URI）。提交前自动 flush 全部脏树
/// （computeFrames=false：remap 保帧；需要重算的脚本显式 flush(h, true)）。
/// 成功后全部缓存树作废（管线直驱容器字节同款语义）。
void facadeTokenCommit(FacadeSession& s, bool reflectionStrings, bool annotations,
                       bool signatures, bool resources);
/// 导出 sidecar（fmt：Enigma/Tiny-V2/Tiny-V1/ProGuard/SRG/Simple/R8）。
void facadeMappingDump(FacadeSession& s, const std::string& path, const std::string& fmt);
/// (class, method, field) 计数。
std::tuple<ca::usize, ca::usize, ca::usize> facadeMappingCounts(FacadeSession& s);

// ── 容器完整性 / 批量改名 / shadow 显示层（实测补刀批） ──────────────────

/// 落账全部挂账的类改名条目搬移（老 URI 字节 → 新 URI + 索引迁移）；
/// 返回 "old -> new" 迁移清单。write_back/flush/save/export 出口自动调用，
/// 亦可脚本显式调用。
std::vector<std::string> facadeSyncEntries(FacadeSession& s);

struct VerifyIssue
{
    std::string entry, detail;
};

/// 容器完整性报告（=外部 entry-probe oracle 的 SDK 内建等位物）。
struct ContainerVerifyReport
{
    ca::usize match = 0, mismatch = 0, malformed = 0, depMissing = 0, nonClass = 0;
    ca::usize frameNotOk = 0;   ///< 帧门拒绝：数据流 not-ok / SMT 读↔算对拍不符
    ca::usize frameSkipped = 0; ///< 帧门跳过：jsr/ret 传统形态（显式跳过计数）
    std::vector<VerifyIssue> mismatchDetails;   ///< entry 路径 ↔ this_class 不符
    std::vector<VerifyIssue> malformedDetails;  ///< 解析失败
    std::vector<VerifyIssue> depMissingDetails; ///< 引用的非 JDK 类不在容器内
    std::vector<VerifyIssue> frameNotOkDetails; ///< 帧门拒绝定位（类条目 + 方法 + 原因）
};

/// 全量体检：逐 *.class 条目解析（malformed）、entry 名 ↔ 声明名比对（mismatch）、
/// 常量池引用的容器外非 JDK 类清点（dep_missing）。
/// 逐方法 BestEffort 帧数据流加既有 StackMapTable 读↔算对拍（frame_not_ok；jsr/ret 传统形态显式跳过计数）。
/// 与数据无关，只读。
ContainerVerifyReport facadeVerifyContainer(FacadeSession& s);

struct SanitizeLvtReport
{
    ca::usize dropped = 0, deduped = 0, classes = 0;
};

/// LVT 清洗（G1 复现盘：Invalid start_pc / Duplicated LVT entry）：
/// 全类逐方法剔除 start/end 锚点已脱链（pc 不落在存活指令/方法末尾）的
/// LocalVariableTable 行、按 (slot,start,end,name,desc) 去重；改动标脏。
SanitizeLvtReport facadeSanitizeLvt(FacadeSession& s);

struct RejectedSuggestion
{
    std::string kind;      ///< class/package/field/method
    std::string owner;     ///< class/package 建议为空
    std::string name;      ///< 原名（oldName）
    std::string desc;      ///< field/method 为空
    std::string newName;
    std::string source;
    std::string reason;    ///< conflict/not_found/schema/...（rejectionReasonName 口径）
    std::string detail;    ///< 自含两侧坐标的撞名定位（撞在哪个槽、双方 owner/old/new）
};

struct SuggestionRunReport
{
    ca::usize proposed = 0, accepted = 0, rejected = 0, renamedMembers = 0;
    /// 被拒流水（fail-closed 报错面）：脚本侧可直接读 owner/old/new/撞名对象定位，
    /// 不再只拿计数。
    std::vector<RejectedSuggestion> rejectedEntries;
};

/// 继承闭包单类信息（name + 直接 super + 直接接口）。
struct HierarchyClass
{
    std::string              name, superName;
    std::vector<std::string> interfaces;
};

/// 继承闭包查询结果：闭包内类（self 先序 BFS）+ 沿途声明成员集
/// （methods/fields 元组 = (owner, name, desc, access)；只含容器内类）。容器外
/// 父类/接口（java/lang/Object 常态）不入闭包。
struct ClassHierarchyReport
{
    std::vector<HierarchyClass> classes;
    std::vector<std::tuple<std::string, std::string, std::string, int>> methods;
    std::vector<std::tuple<std::string, std::string, std::string, int>> fields;
};

/// 继承闭包查询（super 链 + 全部接口传递闭包 + 沿途成员集）；起点类不存在抛
/// StaleRefError。
ClassHierarchyReport facadeClassHierarchy(FacadeSession& s, const std::string& name);

/// 批量改名（mjt rename --suggestions --apply 的 SDK 等位物）：读建议文件
/// （v1 schema，mjbase/renamer/name_suggestion_file）→ RenamerEngine 全量裁决
/// + 应用（planOnly=false）。policy：bytecode-only / bytecode-reflect /
/// bytecode-metadata / all。成功后 clearTrees+rebuildIndex；plan/映射收进
/// rename token（mapping_dump/mapping_counts 直接可用）。
SuggestionRunReport facadeRenameApplySuggestions(FacadeSession& s, const std::string& path,
                                                 const std::string& policy);

struct ShadowGenReport
{
    ca::usize classes = 0, methods = 0, fields = 0, kept = 0;
};

/// 机械占位名批量生成（mjt shadow 的 SDK 等位物，#1072 钉死规则 + token 补号）。
/// 幂等：已登记条目保留。覆盖会话 shadow 表。
ShadowGenReport facadeShadowGenerate(FacadeSession& s);

/// 载入 shadow sidecar（严格 schema 入口；session.shadowTable 整表替换）；
/// 返回条目数。
ca::usize facadeShadowLoadFile(FacadeSession& s, const std::string& path);

/// 会话 shadow 表写出 sidecar（v2 JSON，token 列随行）。
void facadeShadowDumpFile(FacadeSession& s, const std::string& path);

/// 会话 shadow 表全条目：(kind, owner, desc, raw, shadow, token8)；
/// kind ∈ class/field/method。空表（未生成/未载入）→ 空列表。
std::vector<std::tuple<std::string, std::string, std::string, std::string, std::string,
                       std::string>>
facadeShadowEntries(FacadeSession& s);

// ── 工具等位物批（退役 MCP 工具的 SDK 语义迁位；jar_diff/jar_fix/对比/侧车） ──

/// 单条目字节级 diff（mjbase diffContainers 同口径：单一公共前后缀收缩，
/// 一个 range 覆盖第一差异字节到最后差异字节）。
struct JarByteRange
{
    ca::usize offset        = 0;
    ca::usize beforeLength = 0;
    ca::usize afterLength  = 0;
};

struct JarByteDiff
{
    std::string             uri;
    ca::usize               beforeSize = 0;
    ca::usize               afterSize  = 0;
    std::vector<JarByteRange> ranges;
};

/// 会话容器 vs 外部参考 JAR 的全资源字节比较（retired jar_diff 等位物）。
/// 计数口径：workspaceOnly = 仅会话容器有；referenceOnly = 仅参考有；
/// modified = 两侧都有但字节不同（清单不含三者，只含差异条目）。
struct JarDiffReport
{
    std::string             referencePath;
    ca::usize               workspaceOnly = 0, referenceOnly = 0, modified = 0;
    std::vector<JarByteDiff> diffs;
};

/// jar_diff：参考 JAR 导入临时容器后与会话容器全量比对；uri 升序。
JarDiffReport facadeJarDiff(FacadeSession& s, const std::string& referencePath);

/// 容器深拷贝（opt_preview 试算隔离面；workspace cloneContainer 同口径）。
std::unique_ptr<mjbase::model::ResourceContainer> facadeCloneContainer(const FacadeSession& s);

/// diffContainers 同口径字节 diff（jar_diff / opt_preview 共用算法面）；
/// uri 升序，逐条目单次公共前后缀收缩。
std::vector<JarByteDiff> facadeDiffContainers(const mjbase::model::ResourceContainer& before,
                                              const mjbase::model::ResourceContainer& after);

/// 单个修复候选问题（retired jar_fix 扫描口径）。
struct JarRepairIssueView
{
    std::string uri, kind, message;
    ca::usize   size = 0;
    bool        selected = false;
};

struct JarRepairReport
{
    ca::usize                        resourceCount = 0, classCount = 0;
    std::vector<JarRepairIssueView>  issues;
    /// apply 时实际移除的条目（analyze 恒空）。
    std::vector<std::string>         removed;
};

/// jar_fix_analyze：只读扫描（invalid_class = ClassResource 过不了 Jasm 校验；
/// invalid_class_entry = .class 扩展名但不是 ClassResource；corrupt_output_marker
/// = uri 含 corrupt_output_stream 标记）。selected 按 request 开关回填。
JarRepairReport facadeJarRepairAnalyze(FacadeSession& s, bool removeInvalidClassEntries,
                                       bool removeCorruptOutputMarkers);

/// jar_fix_apply：同扫描后移除全部 selected 条目（索引/树缓存同步清理）。
JarRepairReport facadeJarRepairApply(FacadeSession& s, bool removeInvalidClassEntries,
                                     bool removeCorruptOutputMarkers);

/// 单后端反编译产物（retired decompiler_compare 的 source 形状）。
struct DecompileCompareSource
{
    std::string internalName, backend, decompilerJar, sourceScope, source;
};

struct DecompileCompareReport
{
    std::string                        internalName;
    std::vector<DecompileCompareSource> sources;
};

/// decompiler_compare：会话容器导出快照后用 CFR 与 Vineflower 各跑一次同名类，
/// 双源并列返回。后端不可用（jar/java 发现失败）fail-closed 抛错。
DecompileCompareReport facadeDecompilerCompare(FacadeSession& s, const std::string& name,
                                               const std::string& cfrJar,
                                               const std::string& vineflowerJar,
                                               const std::string& javaProgram,
                                               std::int64_t       timeoutMs);

/// shadow sidecar 文件面报告（generate 用 assigned* 字段，prune 用 removed）。
struct ShadowSidecarReport
{
    std::string file;
    ca::usize   assignedClasses = 0, assignedMethods = 0, assignedFields = 0;
    ca::usize   keptEntries = 0, removed = 0, totalEntries = 0;
};

/// shadow_generate_file：jar 导入临时容器 + 既有 sidecar 幂等回填 +
/// 机械占位名补号后写 sidecar（缺省 `<jar>.mjt-shadow`，file 显式覆盖但
/// 不得指向 jar 本身）。只写 sidecar，永不改 jar。
ShadowSidecarReport facadeShadowGenerateFile(const std::string& jarPath,
                                             const std::string& file);

/// shadow_prune_file：清 sidecar 里 jar 中已不存在的条目；sidecar 缺失报错；
/// removed == 0 不回写文件。
ShadowSidecarReport facadeShadowPruneFile(const std::string& jarPath,
                                          const std::string& file);

/// class_census 文件面报告（数字与导出同库序同口径，S0 基线简报直引）。
struct ClassCensusFileReport
{
    std::string classCensusFile;     ///< class_census.tsv 落盘路径
    std::string containerCensusFile; ///< container_census.tsv 落盘路径
    std::string memberCensusFile;    ///< member_census.tsv 落盘路径（#148 批 2）
    ca::usize   classes       = 0;   ///< 普查类数（class_census 行数）
    ca::usize   members       = 0;   ///< 普查成员数（member_census 行数；对账
                                     ///< 不变式：= Σ 类行 method_count + field_count）
    ca::usize   methods       = 0;
    ca::usize   fields        = 0;
    ca::usize   nativeMethods = 0;
    ca::usize   references    = 0;
    ca::usize   entriesActive    = 0;
    ca::usize   entriesIrregular = 0; ///< 非常规条目数（伪装目录等硬壳形态）
};

/// class_census：jar 全量类普查导出（文件面，不依赖打开容器；#39 deobf
/// 工作流 S0 基线 artifact）。jar → 临时分析库整库导入 → 普查投影（数据
/// 一律来自 AnalysisDb，不重扫容器）→ `class_census.tsv` +
/// `container_census.tsv` + `member_census.tsv` 落 @p outDir。临时库在系统
/// 临时目录即弃，输出目录缺省 `<jar>.census`。TSV 转义/行序/表头版本契约
/// 见 workspace/analysis_census。
///
/// @param jarPath 输入 jar（必须存在；只读，永不改动输入）。
/// @param outDir  输出目录；空 = `<jar>.census`。目录不存在则创建。
ClassCensusFileReport facadeClassCensusFile(const std::string& jarPath,
                                            const std::string& outDir);

// ── 查询面（analysis.db DB-first，语义随 mjt #94；MCP search/xref 的 SDK 等位物）──
// 数据源 = 会话级分析库（SessionAnalysisDb）：首次查询触发建立——容器落账字节
// 深拷贝落盘临时 jar → workspace 打开 → 整库导入（analysis_ingest 同一事实源）
// → SQL 可表达档直查库。编辑边界增量同步：树面写回 / class 级 jasm apply /
// set_class_bytes 落账后按脏类做类事实 upsert + refs 切片 + 常量面批量切片
//（mjbase 0.0.30 replaceConstantFaceSlices），失败 fail-open 到重建；结构变更
//（add/remove/import/rename/token 提交）标 stale，下次查询全量重建——rename
// 会留幽灵类行（mjbase 类身份按 internal_name 只增不删），成员增删改名同理
//（成员行同纪律），全量重建是唯一不引入遮蔽复杂度的出口。脏树不参与口径保持
//（未 write_back 的树面编辑不可见）。regex（SQLite 无原生等价）与 query 边界态
//（空/超 1024 字节，校验报错由引擎面给出）回落引擎活扫描：走每命令一次性临时
// 库上下文（AnalysisQueryContext，恒查当前落账字节）。

/// search 分面请求（bind 层 kwargs 收集；kind 决定哪些过滤位合法，错位
/// fail-closed 抛 std::invalid_argument → Python ValueError）。
struct SearchRequest
{
    std::string kind;          ///< classes / members / strings / numbers
    std::string query;
    std::string matchMode;     ///< contains（缺省）/ prefix / exact / regex；numbers 无此面
    bool        caseSensitive = false;
    std::string owner;         ///< members/strings/numbers：类内部名字节精确作用域
    std::string packagePrefix; ///< 类内部名字节前缀作用域（classes 亦可用）
    std::string memberKind;    ///< members 面：空 / field / method
    std::string stringKind;    ///< strings 面：空 / string_literal / utf8_name /
                               ///< utf8_descriptor / utf8_classref
    ca::i32     opcode = -1;   ///< numbers 面：>= 0 只取该 opcode 的方法体行
};

/// search 命中行（MCP searchHitJson 同形：类行类名键 = class，成员级行宿主类
/// 键 = owner——bind 层按 kind 投影；strings 行带 stringKind，其余行空）。
struct SearchRow
{
    std::string resourceUri;
    std::string kind;       ///< class/field/method/constant_pool_string/
                            ///< constant_pool_utf8/resource_string/
                            ///< constant_pool_number/instruction_number
    std::string owner;      ///< 类行 = 内部名；其余 = 宿主类（资源串行为空）
    std::string name;
    std::string descriptor;
    ca::i32     instructionIndex = -1;
    std::string value;
    std::string stringKind; ///< strings 行：string_literal / utf8_name /
                            ///< utf8_descriptor / utf8_classref
};

/// search 四档（classes/members/strings/numbers）。DB-first 语义与 MCP 同形：
/// contains/prefix/exact 直查临时分析库；regex 与 query 边界态回落引擎活扫描；
/// strings 的资源串半边（owner 与 packagePrefix 均空时）与 numbers 的两段式
/// （SQL 收窄键超集 → constant_scan::numbersEqual 终审）在客户端收口。行序：
/// 类/成员库行序 = 引擎命中行全序，strings/numbers 经引擎出口收口
/// （sortAndDeduplicateSearchHits 七元组全序 + 去重）。
std::vector<SearchRow> facadeSearch(FacadeSession& s, const SearchRequest& request);

/// xref 分面请求。target ∈ class/method/field；direction ∈ to/from
/// （from 仅 method = 来源方法发出的引用，引擎 callees 切片面同口径）。
struct XrefRequest
{
    std::string target;     ///< class / method / field
    /// to（缺省）/ from；缺省初始化 "to"——C++ 直构（测试/内嵌调用）不填
    /// direction 即 to 面；门面对空串照旧 fail-closed（词表守卫），默认值
    /// 只兜直构面（CI 实证：无默认值时直构空串会被方向守卫拦下，遮住
    /// 后续 StaleRef/回填路径）。
    std::string direction  = "to";
    std::string owner;      ///< class = 目标类内部名；method/field = 宿主类
    std::string name;       ///< method/field 目标成员名
    std::string descriptor; ///< method/field 目标描述符；空 = 按宿主类名称唯一
                            ///< 解析回填（重载歧义/名字不存在 → invalid_argument）
};

/// xref 命中行（MCP referenceJson 同形；pysdk 会话无支撑容器挂载，supporting
/// 恒 false、supportId 恒空——键位保留对齐 MCP 行形）。
struct XrefRow
{
    std::string sourceClass;
    std::string sourceMethod;
    std::string sourceDescriptor;
    ca::i32     instructionIndex = -1;
    bool        supporting       = false;
    std::string supportId;
    std::string target;      ///< 成员目标 = owner.name+desc 拼接；类目标 = 内部名
    std::string kind;        ///< direct（to-method/to-field/from-method）/
                             ///< type（to-class）
};

/// xref 引用查询（references to/from）。目标三元组/类名必须显式给出（descriptor
/// 空时按宿主类名称唯一解析回填，随 pysdk 成员寻址惯例）；库行按
/// finalizeReferenceRows 收口（引擎 sortReferences 全序）。
std::vector<XrefRow> facadeXref(FacadeSession& s, const XrefRequest& request);

/// 层次闭包分面请求（bind 层 kwargs 收集；词表外/错位 fail-closed 抛
/// std::invalid_argument → Python ValueError）。
struct HierarchyRequest
{
    std::string kind;              ///< super_chain / direct_subclasses /
                                   ///< all_subclasses / implementors
    std::string query;             ///< 起点类内部名（库行 internal_name 精确等值）
    std::optional<ca::i64> limit;  ///< 缺省 nullopt = 全量（非 Paged 直查）；与
                                   ///< offset 成对给出（缺一 → invalid_argument）
    std::optional<ca::i64> offset; ///< 页起始行偏移（*Paged 变体透传）
};

/// 层次闭包命中行（命中类内部名 + 关联活跃条目 URI，扁平两键）。
struct HierarchyRow
{
    std::string resourceUri; ///< 命中类关联的活跃条目 path；未登记的 super 链尾
                             ///< 名（如 java/lang/Object）不在库 → 空串
    std::string className;   ///< 命中类内部名
};

/// 层次闭包查询（analysis.db DB-only，无引擎回落——闭包在 workspace 引擎侧
/// 没有等价面；DB 打不开/Schema 失配走 dbQueryError 明确文本）。四档随 mjbase
/// AnalysisDb（0.0.28）：
/// - super_chain：向上全链，含自身、最近在前；未登记父类名计入链尾后停止，
///   成环在首次重复处截断（链序 = 库面原序，不重排）；
/// - direct_subclasses：直接子类（仅 extends 边），internal_name 升序；
/// - all_subclasses：传递闭包后代（不含自身），internal_name 升序；
/// - implementors：接口实现者 = 接口自身闭包（含子接口）+ 实现者全部后代，
///   internal_name 升序。
/// 分页：limit/offset 仅闭包两方向有 *Paged 变体（allSubclassesPaged /
/// implementorsPaged）——透传窗口，契约 = 全量结果 = 各页按 offset 升序拼接
///（limit=0 空页、offset 超闭包空页、负值库面 Invalid → RuntimeError）；
/// super_chain/direct_subclasses 错位传分页 fail-closed。起点类未登记 →
/// invalid_argument（mjbase 各面未登记起点返回空表，pysdk 面升格为明确寻址
/// 错误）。可达闭包（storeClosureBatch 家族，需先跑闭包批次）不在本面。
std::vector<HierarchyRow> facadeHierarchy(FacadeSession& s, const HierarchyRequest& request);

// ── 会话库边界（编辑落账面挂钩；pysdk_jasm 的 apply 族共用） ────────────────

/// 标记会话分析库失真（结构变更面：import/add/remove/set_entry_bytes/rename/
/// token 提交/建议应用）。下次查询全量重建；库未建立时零成本。恒不抛。
void facadeInvalidateAnalysisDb(FacadeSession& s);

/// 内容编辑落账后的会话库增量同步（@p name = 编辑后类内部名；调用前提 =
/// 容器字节已是编辑后状态）。库未建立 / 已失真 → 零成本直通；同步失败
///（DB 错误 / 抽取失败 / 成员幽灵）→ fail-open：库标 stale，下次查询重建，
/// 编辑命令本身照常成功。DeadlineExceeded 不吞（协作层取消语义）。
void facadeSyncAnalysisDbAfterEdit(FacadeSession& s, const std::string& name);

}   // namespace mjt::pysdk
