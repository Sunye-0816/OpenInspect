// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// “对接”页里的“网页加密”（接口文档 3.29）：在另一个端口上多收 https://。设置和证书自己保存，和 integration.json 无关；
// 存了马上生效。工控机自己用 http://127.0.0.1 总能打开，设错了在那里改回来。

import { useEffect, useState } from "react";
import { api } from "../api/client";
import { ApiError, describeError } from "../api/errors";
import type { HttpAccess, HttpsState } from "../api/types";
import { savePem } from "../certificates";
import {
    addressAfter,
    httpsAddresses,
    type HttpsForm,
    httpsFormOf,
    httpsItem,
    httpsPortProblem,
    missingNames,
    sameHttps,
    settingsOf,
} from "../https";
import { CertificateFacts } from "./CertificateFacts";
import { ConfirmDialog } from "./ConfirmDialog";
import { SelectField, Switch, TextField } from "./LinkFields";
import { GenerateCertificateDialog, ImportCertificateDialog } from "./WebCertificateDialogs";

interface Props {
    state: HttpsState;
    isAdmin: boolean;
    local: boolean; // 页面是在工控机上打开的
    locked: boolean; // 登录失效，先不能改
    onState(state: HttpsState): void;
    onDirtyChange(dirty: boolean): void;
}

const HTTP_TEXT: Record<HttpAccess, string> = {
    allow: "照样能用",
    redirect: "不能用，自动转到加密的地址",
};

const MOVE_DELAY_MS = 1500; // 换地址之前留一点时间，看得到“已保存”

function errorText(e: unknown): string {
    if (!(e instanceof ApiError)) return String(e);
    return e.status === 400 && e.reason === ""
        ? `${describeError(e)}（${e.message}）`
        : describeError(e);
}

function Status({ state }: { state: HttpsState }) {
    const item = httpsItem(state, Date.now());
    const addresses = state.enabled ? httpsAddresses(state) : [];
    return (
        <div className="link-status" data-testid="status-https">
            <p className={`link-state ${item === null ? "" : `integration-${item.level}`}`}>
                {item?.text ?? "没打开"}
            </p>
            {item !== null && item.detail !== "" && <p className="link-detail">{item.detail}</p>}
            {state.enabled && state.listen === "127.0.0.1" ? (
                <p className="link-detail">
                    服务只收这台电脑自己的连接，别的电脑打不开。要打开，再运行一次安装程序，勾上“允许局域网里别的电脑用浏览器打开界面”。
                </p>
            ) : (
                addresses.length > 0 && (
                    <p className="link-detail">
                        从别的电脑打开：
                        {addresses.map((url) => (
                            <a key={url} href={url} target="_blank" rel="noreferrer">
                                {url}
                            </a>
                        ))}
                    </p>
                )
            )}
        </div>
    );
}

function Certificate(props: {
    state: HttpsState;
    isAdmin: boolean;
    locked: boolean;
    onDialog(dialog: "generate" | "import"): void;
}) {
    const { state, isAdmin, locked, onDialog } = props;
    const { certificate } = state;
    const missing = missingNames(state);
    return (
        <section className="link-fields" aria-label="网页的证书">
            {certificate === null ? (
                <p className="link-note">还没有证书。打开加密时自动生成一张。</p>
            ) : (
                <>
                    <p>
                        {certificate.source === "generated"
                            ? "现在用的是软件自己生成的证书"
                            : "现在用的是导入的证书"}
                    </p>
                    <CertificateFacts certificate={certificate} testId="web-certificate" />
                    {certificate.self_signed && (
                        <p className="link-note">
                            别的电脑的浏览器不认识这张证书，会提示“不安全”。下载它，在那台电脑上装到“受信任的根证书颁发机构”，就不再提示。
                        </p>
                    )}
                    {missing.length > 0 && (
                        <p className="plain-warn">
                            这台电脑现在的名字或地址 {missing.join("、")}{" "}
                            不在证书上，用它打开时浏览器会报名字不对。重新生成一张就好。
                        </p>
                    )}
                </>
            )}
            <div className="link-test">
                {certificate !== null && (
                    <button
                        type="button"
                        onClick={() => savePem(certificate.pem, "OpenInspect.crt")}
                    >
                        下载证书
                    </button>
                )}
                {isAdmin && (
                    <>
                        <button
                            type="button"
                            disabled={locked}
                            onClick={() => onDialog("generate")}
                        >
                            {certificate === null ? "生成…" : "重新生成…"}
                        </button>
                        <button type="button" disabled={locked} onClick={() => onDialog("import")}>
                            导入…
                        </button>
                    </>
                )}
            </div>
        </section>
    );
}

export function WebEncryption(props: Props) {
    const { state, isAdmin, local, locked, onState, onDirtyChange } = props;
    const [draft, setDraft] = useState<HttpsForm | null>(null); // 没在改时为 null，跟着服务走
    const [checked, setChecked] = useState(false);
    const [busy, setBusy] = useState(false);
    const [ask, setAsk] = useState(false);
    const [dialog, setDialog] = useState<"generate" | "import" | null>(null);
    const [message, setMessage] = useState<{ level: "ok" | "error"; text: string } | null>(null);

    const saved = httpsFormOf(state);
    const form = draft ?? saved;
    const dirty = isAdmin && !sameHttps(form, saved);
    useEffect(() => onDirtyChange(dirty), [dirty, onDirtyChange]);
    useEffect(() => () => onDirtyChange(false), [onDirtyChange]);

    const problem = checked ? httpsPortProblem(form.port, location) : null;

    function change(changes: Partial<HttpsForm>) {
        setDraft({ ...form, ...changes });
        setMessage(null);
    }

    // 要断开现在这个页面，或者要让别的电脑用不了旧地址，先问。
    const after = addressAfter(settingsOf(form), location, local);
    const closesHttp =
        form.enabled && form.http === "redirect" && !(saved.enabled && saved.http === "redirect");

    function submit() {
        setMessage(null);
        setChecked(true);
        if (httpsPortProblem(form.port, location) !== null) return;
        if (closesHttp && after !== null && location.protocol === "https:") {
            // 关 http:// 要等新端口起来了再存一次，那时这个页面已经断开，存不了。
            setMessage({ level: "error", text: "一次改一样：先换端口，到新地址以后再关 http://" });
            return;
        }
        if (closesHttp || after !== null) setAsk(true);
        else void save();
    }

    async function save() {
        setAsk(false);
        setBusy(true);
        const settings = settingsOf(form);
        try {
            let next = await api.saveHttps(closesHttp ? { ...settings, http: "allow" } : settings);
            if (closesHttp && next.running) next = await api.saveHttps(settings);
            onState(next);
            if (closesHttp && !next.running) {
                // 加密的端口没起来就关掉 http://，别的电脑会一个地址都打不开。
                setMessage({
                    level: "error",
                    text: "加密的端口没起来，所以 http:// 还开着。先看上面的原因",
                });
                return;
            }
            setDraft(null);
            setChecked(false);
            setMessage({ level: "ok", text: "已保存，已经生效" });
            if (after !== null && after !== "lost" && next.running) {
                setTimeout(() => location.assign(after), MOVE_DELAY_MS);
            }
        } catch (e) {
            setMessage({ level: "error", text: `没存上：${errorText(e)}` });
        } finally {
            setBusy(false);
        }
    }

    const certificateDone = (next: HttpsState, text: string) => {
        setDialog(null);
        onState(next);
        setMessage({ level: "ok", text });
    };

    const question = [
        closesHttp &&
            "保存以后，别的电脑只能用加密的地址打开，用旧地址的会自动转过去。先在别的电脑上试过加密的地址能打开，再选这个。",
        after === "lost" && "这个页面是从加密的地址打开的，关掉以后会断开，要换成 http:// 的地址。",
        after !== null && after !== "lost" && `这个页面会转到 ${after}，要重新登录。`,
        "设错了，在工控机上打开 OpenInspect 改回来。",
    ];
    return (
        <section className="link-card" aria-label="网页加密">
            <h3>网页加密（HTTPS）</h3>
            {!state.supported ? (
                <p className="link-note" data-testid="https-unsupported">
                    这个版本不带加密。
                </p>
            ) : (
                <>
                    <Status state={state} />
                    {isAdmin && (
                        <fieldset className="link-fields" disabled={locked || busy}>
                            <Switch
                                label="打开网页加密"
                                checked={form.enabled}
                                onChange={(enabled) => change({ enabled })}
                            />
                            <TextField
                                label="加密的端口"
                                value={form.port}
                                problem={problem ?? undefined}
                                onChange={(port) => change({ port })}
                            />
                            <SelectField
                                label="别的电脑用 http://"
                                value={form.http}
                                options={HTTP_TEXT}
                                note="工控机自己总能用 http://127.0.0.1 打开"
                                onChange={(http) => change({ http })}
                            />
                            <div className="link-test">
                                <button
                                    type="button"
                                    className="primary"
                                    disabled={!dirty && state.error === null}
                                    onClick={submit}
                                >
                                    {busy ? "正在保存…" : "保存网页加密"}
                                </button>
                                {dirty && (
                                    <button
                                        type="button"
                                        onClick={() => {
                                            setDraft(null);
                                            setChecked(false);
                                        }}
                                    >
                                        不改了
                                    </button>
                                )}
                                {message !== null && (
                                    <p
                                        className={`link-result integration-${message.level}`}
                                        role="status"
                                        data-testid="https-message"
                                    >
                                        {message.text}
                                    </p>
                                )}
                            </div>
                        </fieldset>
                    )}
                    <Certificate
                        state={state}
                        isAdmin={isAdmin}
                        locked={locked || busy}
                        onDialog={(next) => {
                            setMessage(null);
                            setDialog(next);
                        }}
                    />
                </>
            )}
            {ask && (
                <ConfirmDialog
                    title="保存网页加密"
                    message={question.filter((q) => q !== false).join("")}
                    confirmText="保存"
                    danger={false}
                    onConfirm={() => void save()}
                    onCancel={() => setAsk(false)}
                />
            )}
            {dialog === "generate" && (
                <GenerateCertificateDialog
                    names={state.suggested_names}
                    onDone={(next) => certificateDone(next, "换上了新生成的证书")}
                    onCancel={() => setDialog(null)}
                />
            )}
            {dialog === "import" && (
                <ImportCertificateDialog
                    onDone={(next) => certificateDone(next, "换上了导入的证书")}
                    onCancel={() => setDialog(null)}
                />
            )}
        </section>
    );
}
