// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0

export const stamp = (time: string) => time.slice(0, 23).replace("T", " ");

export function checks(
    labels: Record<string, string>,
    values: string[],
    set: (v: string[]) => void,
) {
    return Object.entries(labels).map(([id, name]) => (
        <label key={id}>
            <input
                type="checkbox"
                checked={values.includes(id)}
                onChange={(e) =>
                    set(e.target.checked ? [...values, id] : values.filter((v) => v !== id))
                }
            />
            {name}
        </label>
    ));
}
