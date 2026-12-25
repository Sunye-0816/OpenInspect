// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 接口出错时的返回（docs/api/service-api.md 第 1 节）：{"error": {"code", "reason", "message"}}。
// 程序按 code 和 reason 判断；message 是服务给人看的英文说明，界面只在详情里显示。

export class ApiError extends Error {
    // HTTP 状态码；0 表示没连上服务（网络不通、服务没开）。
    readonly status: number;
    readonly code: string;
    // 细分原因，没有时为空字符串。
    readonly reason: string;
    // 429 的 Retry-After（秒），没有时为 null。
    readonly retryAfterSec: number | null;
    // 解析过的整个正文，没有或不是 JSON 时为 null。有的错误在 error 之外还带别的字段，
    // 例如流程文件不在时的 path、shared_with。
    readonly body: unknown;

    constructor(
        status: number,
        code: string,
        reason: string,
        message: string,
        retryAfterSec: number | null = null,
        body: unknown = null,
    ) {
        super(message);
        this.name = "ApiError";
        this.status = status;
        this.code = code;
        this.reason = reason;
        this.retryAfterSec = retryAfterSec;
        this.body = body;
    }
}

function isRecord(v: unknown): v is Record<string, unknown> {
    return typeof v === "object" && v !== null && !Array.isArray(v);
}

// 正文不是接口文档的格式时（比如中间的代理给的错误页）按 HTTP 状态码给一个 code。
function codeFromStatus(status: number): string {
    switch (status) {
        case 400:
            return "InvalidArgument";
        case 401:
            return "Unauthenticated";
        case 403:
            return "PermissionDenied";
        case 404:
            return "NotFound";
        case 409:
            return "FailedPrecondition";
        case 429:
            return "TooManyRequests";
        case 503:
            return "Unavailable";
        case 504:
            return "DeadlineExceeded";
        default:
            return "Internal";
    }
}

// 把出错的回复转成 ApiError。body 是解析过的 JSON，解析不了时传 null。
export function toApiError(status: number, body: unknown, retryAfter: string | null): ApiError {
    let code = codeFromStatus(status);
    let reason = "";
    let message = `HTTP ${status}`;
    const error = isRecord(body) ? body.error : undefined;
    if (isRecord(error)) {
        if (typeof error.code === "string" && error.code !== "") code = error.code;
        if (typeof error.reason === "string") reason = error.reason;
        if (typeof error.message === "string") message = error.message;
    }
    let retryAfterSec: number | null = null;
    if (retryAfter !== null && /^\d{1,6}$/.test(retryAfter.trim())) {
        retryAfterSec = Number(retryAfter.trim());
    }
    return new ApiError(status, code, reason, message, retryAfterSec, body);
}

// 令牌过期或者服务不认识（退出过、服务重启过、账号改了）：要清掉令牌，重新登录。
export function isTokenRejected(e: ApiError): boolean {
    return (
        e.code === "Unauthenticated" &&
        (e.reason === "token_expired" || e.reason === "token_invalid")
    );
}

const REASON_TEXT: Record<string, string> = {
    bad_credentials: "用户名或密码不对",
    token_expired: "登录已过期，请重新登录",
    token_invalid: "登录已失效（服务重启过，或者账号改了），请重新登录",
    no_users: "还没有账号，先在工控机的开始菜单打开“OpenInspect → 添加账号”，建一个管理员",
    wrong_password: "现在的密码不对",
    bad_password: "密码不能用：至少 8 个字符，不能太长",
    user_exists: "已经有这个名字",
    user_not_found: "这个账号已经被删了",
    own_account: "自己的账号不能在这里改",
    login_required: "请先登录",
    host_not_allowed: "服务不接受这个地址，请用 IP 地址打开界面",
    origin_not_allowed: "服务不接受这个页面的连接",
    too_many_connections: "连到服务的页面太多，请关掉不用的页面",
    running: "正在运行，请先停止",
    starting: "正在开始运行，请稍候",
    stopping: "正在停止运行，请稍候",
    needs_stop: "这个参数要先停止运行才能改",
    operator_changed: "这个算子的脚本改过了，要停止再开始运行才能在这里改",
    flow_file_changed: "流程文件在开始运行以后改过，要停止再开始运行才能在这里改",
    station_not_found: "工位文件里没有这个工位",
    station_file_invalid: "工位文件有错，先把工位文件改好",
    record_not_found: "这条记录已经删了",
    image_gone: "图已经删了",
    records_unavailable: "记录库打不开，检测照常运行，请看服务日志",
    file_not_found: "文件不存在",
    locked: "别人正在改",
    bad_name: "名字不能用",
    too_many_uploads: "同时上传的文件太多，请等别的传完",
    disk_full: "服务那台电脑的磁盘空间不够",
    upload_not_found: "传上去的文件已经不在了，请再点一次",
    bad_model: "模型文件不对",
    model_exists: "已经有同名的模型，请换个名字",
    model_not_found: "这个模型已经删了",
    model_in_use: "还在用这个模型，现在不能删",
    font_not_found: "这个字模文件已经删了",
    font_in_use: "还在用这个字模，现在不能删",
    bad_font: "字模文件的内容不对",
    bad_script: "脚本有错，没有存",
    file_exists: "刚刚有人存了同名的",
    operator_not_found: "这个算子已经删了",
    operator_in_use: "还在用这个算子，现在不能删",
    python_unavailable: "这台电脑没装 Python 算子，或者它的运行环境坏了",
    bad_package: "这个包装不了",
    missing_packages: "还缺别的包",
    package_in_use: "还有别的包要用它",
    training_unavailable: "这台电脑的训练环境现在不能用",
    bad_dir: "这个位置不能放训练环境：要直接放在本机硬盘的根目录下，而且是新的或者空的",
    job_running: "有训练任务在跑，等它做完再来",
    job_not_found: "这个任务的记录已经删了",
    dataset_exists: "已经有同名的数据集，请换个名字",
    dataset_not_found: "这个数据集已经删了",
    bad_path: "有文件的名字或位置不能用",
    too_many_files: "文件太多，一个数据集最多 20000 个",
    dataset_not_ready: "数据集还没检查通过，先去“数据集”里检查",
    dataset_mismatch: "这个数据集不能做这种训练",
    labeled_here: "这个数据集在界面里标过，只能再传图片，不能传标注文件",
    revision_mismatch: "别人刚改过，请重新打开",
    bad_labels: "标注的内容不对",
    bad_class: "类别的名字不能用：最多 64 个字，不能重复",
    class_in_use: "还有目标用着这个类别",
    cannot_continue: "这个模型不能接着训练：任务和尺寸要一样，还要带着检查点",
    cannot_stop: "现在不能提前结束：还没跑完一轮，或者已经在转换了",
    weights_missing: "权重还没下好",
    busy: "正在试跑、批量重跑或者做显卡检查，等它做完再来",
    check_running: "正在做显卡检查，等它做完，或者到“模型”页取消",
    check_needed: "要先通过显卡检查才能打开",
    acceleration_unavailable: "显卡加速现在不能用",
    bad_runtime: "不是要的那个文件，或者没下完整，请重新下载",
    sample_not_found: "样图已经删了",
    gated: "这个权重要自己申请、下载，再从文件导入",
    license_not_accepted: "要先同意许可证",
    assistant_off: "标注助手没开着",
    assistant_busy: "排队等标注助手的太多，请稍等再点",
    not_supported: "现在这个模型不会做这件事",
    bad_image: "这张图打不开",
    nothing_to_label: "所有的图都标好了，没有要自动标的",
    header_value_missing: "有请求头没填值",
    test_running: "上一条测试消息还没有结果",
    not_running: "没在运行",
    not_ready: "相机没连上",
    not_command: "这个工位的拍照方式不是“等信号拍照”",
    https_required: "服务现在只能用加密的地址（https://）打开，刷新页面会自动转过去",
    mes_unreachable: "连不上 MES，或者它不收加密连接",
    no_certificate: "还没有证书",
    bad_certificate: "证书看不懂，或者不能给服务器用",
    key_mismatch: "私钥和证书不是一对",
    certificate_expired: "证书过期了，或者还没到生效时间",
    bad_names: "名字不能用：只能是主机名或者 IP 地址",
    client_not_found: "名单里已经没有这个客户端",
};

const CODE_TEXT: Record<string, string> = {
    InvalidArgument: "请求的内容不对",
    NotFound: "找不到要的东西",
    AlreadyExists: "已经有了",
    FailedPrecondition: "现在不能这样做",
    PermissionDenied: "没有权限",
    Unavailable: "服务暂时不可用，请稍后再试",
    Internal: "服务内部出错，请看服务的日志",
    DeadlineExceeded: "服务处理超时",
    Unauthenticated: "请先登录",
};

// 给人看的中文说明。
export function describeError(e: ApiError): string {
    if (e.status === 0) return "连不上检测服务";
    if (e.code === "TooManyRequests") {
        return e.retryAfterSec === null
            ? "登录失败次数太多，请稍后再试"
            : `登录失败次数太多，请 ${e.retryAfterSec} 秒后再试`;
    }
    return REASON_TEXT[e.reason] ?? CODE_TEXT[e.code] ?? `出错了（${e.code}）`;
}
