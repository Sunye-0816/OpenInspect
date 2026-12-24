// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// “对接”页的表单里一格一格的东西。

import { type ReactNode, useId } from "react";

// 一格：名字、输入框、说明；填错时说明换成错在哪。
export function Field(props: {
    label: string;
    note?: string;
    problem?: string;
    children(id: string, describedBy: string | undefined): ReactNode;
}) {
    const id = useId();
    const note = props.problem ?? props.note;
    return (
        <div className={`link-field${props.problem === undefined ? "" : " problem"}`}>
            <label htmlFor={id}>{props.label}</label>
            {props.children(id, note === undefined ? undefined : `${id}-note`)}
            {note !== undefined && (
                <p id={`${id}-note`} className="link-note">
                    {note}
                </p>
            )}
        </div>
    );
}

export function TextField(props: {
    label: string;
    value: string;
    note?: string;
    problem?: string;
    placeholder?: string;
    onChange(value: string): void;
}) {
    return (
        <Field label={props.label} note={props.note} problem={props.problem}>
            {(id, describedBy) => (
                <input
                    id={id}
                    type="text"
                    autoComplete="off"
                    spellCheck={false}
                    value={props.value}
                    placeholder={props.placeholder}
                    aria-invalid={props.problem !== undefined}
                    aria-describedby={describedBy}
                    onChange={(e) => props.onChange(e.target.value)}
                />
            )}
        </Field>
    );
}

export function SelectField<T extends string>(props: {
    label: string;
    value: T;
    options: Readonly<Record<T, string>>;
    note?: string;
    problem?: string;
    onChange(value: T): void;
}) {
    return (
        <Field label={props.label} note={props.note} problem={props.problem}>
            {(id, describedBy) => (
                <select
                    id={id}
                    value={props.value}
                    aria-invalid={props.problem !== undefined}
                    aria-describedby={describedBy}
                    onChange={(e) => props.onChange(e.target.value as T)}
                >
                    {(Object.keys(props.options) as T[]).map((value) => (
                        <option key={value} value={value}>
                            {props.options[value]}
                        </option>
                    ))}
                </select>
            )}
        </Field>
    );
}

export function Switch(props: {
    label: string;
    checked: boolean;
    onChange(checked: boolean): void;
}) {
    return (
        <label className="link-switch">
            <input
                type="checkbox"
                checked={props.checked}
                onChange={(e) => props.onChange(e.target.checked)}
            />
            {props.label}
        </label>
    );
}
