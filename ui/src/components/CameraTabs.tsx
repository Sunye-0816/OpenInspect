// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0

export function CameraTabs({
    inputs,
    current,
    select,
}: {
    inputs: readonly string[];
    current?: string;
    select: (name: string) => void;
}) {
    if (inputs.length < 2) return null;
    return (
        <div className="camera-tabs" role="group" aria-label="选择相机">
            {inputs.map((input) => (
                <button
                    type="button"
                    key={input}
                    aria-pressed={input === current}
                    onClick={() => select(input)}
                >
                    {input}
                </button>
            ))}
        </div>
    );
}
