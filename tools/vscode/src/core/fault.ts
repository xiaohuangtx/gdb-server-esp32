/**
 * The debugger's fault analysis (GET / POST /api/fault): texts for the
 * findings, as main/web/admin.html (Chinese) and main/debug/fault_analyzer.cc
 * (English) word them, and a Markdown report.
 */

export interface FaultFinding {
    code: string;
    address?: number;
    extra?: number;
}

export interface FaultFrame {
    r0: number; r1: number; r2: number; r3: number; r12: number;
    lr: number; pc: number; xpsr: number; sp: number;
    psp: boolean;
    exception: number;
    exception_name?: string;
}

export interface FaultReport {
    fault: boolean;
    exception: number;
    exception_name?: string;
    lockup: boolean;
    at_entry?: boolean;
    source?: string;
    age?: number;
    frame?: FaultFrame;
    status?: { cfsr: number; hfsr: number; mmfar: number; bfar: number };
    instruction?: string;
    findings: FaultFinding[];
}

export type Lang = 'zh' | 'en';

const hex = (n: number | undefined) => '0x' + ((n ?? 0) >>> 0).toString(16).toUpperCase().padStart(8, '0');

const EXCEPTIONS: Record<number, [string, string]> = {
    0: ['线程模式', 'Thread mode'], 1: ['Reset', 'Reset'], 2: ['NMI', 'NMI'], 3: ['HardFault', 'HardFault'],
    4: ['MemManage', 'MemManage'], 5: ['BusFault', 'BusFault'], 6: ['UsageFault', 'UsageFault'],
    7: ['SecureFault', 'SecureFault'], 11: ['SVCall', 'SVCall'], 12: ['DebugMonitor', 'DebugMonitor'],
    14: ['PendSV', 'PendSV'], 15: ['SysTick', 'SysTick'],
};

export function exceptionName(n: number, lang: Lang): string {
    if (n >= 16) {
        return `IRQ ${n - 16}`;
    }
    const names = EXCEPTIONS[n];
    return names ? names[lang === 'zh' ? 0 : 1] : (lang === 'zh' ? `异常 ${n}` : `exception ${n}`);
}

type Text = (f: FaultFinding, lang: Lang) => string;
const at = (f: FaultFinding) => f.address !== undefined;

const TEXTS: Record<string, [Text, Text]> = {
    lockup: [() => '内核锁死（Lockup）：HardFault 或 NMI 处理函数里又出错，或者复位时向量表有问题',
        () => 'Core locked up: a fault in the HardFault handler or NMI, or a bad vector table at reset'],
    iaccviol: [() => 'MPU：从禁止执行或受保护的区域取指令', () => 'MPU: instruction fetch from a no-execute or protected region'],
    daccviol: [f => 'MPU：禁止访问' + (at(f) ? ' ' + hex(f.address) : ''),
        f => at(f) ? `MPU: data access to ${hex(f.address)} not allowed` : 'MPU: data access not allowed'],
    munstkerr: [() => '异常返回出栈时 MPU 错误', () => 'MPU fault while unstacking on exception return'],
    mstkerr: [() => '异常入栈时 MPU 错误（栈溢出？）', () => 'MPU fault while stacking on exception entry (stack overflow?)'],
    mlsperr: [() => '惰性保存 FPU 现场时 MPU 错误', () => 'MPU fault while saving the FPU state lazily'],
    ibuserr: [() => '取指令时总线错误', () => 'Bus error on instruction fetch'],
    preciserr: [f => '数据访问总线错误' + (at(f) ? '，地址 ' + hex(f.address) : ''),
        f => 'Precise data bus error' + (at(f) ? ' at ' + hex(f.address) : '')],
    impreciserr: [() => '数据访问总线错误（不精确）：压栈的 PC 已经越过了出错的写操作，出错的指令在它前面几条',
        () => 'Imprecise data bus error: the stacked PC is past the store that failed'],
    unstkerr: [() => '异常返回出栈时总线错误', () => 'Bus error while unstacking on exception return'],
    stkerr: [() => '异常入栈时总线错误（栈溢出？），压栈的寄存器不可信',
        () => 'Bus error while stacking on exception entry (stack overflow?), the stacked frame is unreliable'],
    lsperr: [() => '惰性保存 FPU 现场时总线错误', () => 'Bus error while saving the FPU state lazily'],
    undefinstr: [() => '未定义指令', () => 'Undefined instruction'],
    invstate: [() => '非法状态：在 Thumb 位为 0 的状态下执行了指令', () => 'Invalid state: executed with the Thumb bit clear'],
    invpc: [() => '异常返回时 EXC_RETURN 或 PC 非法（栈被破坏？）', () => 'Invalid EXC_RETURN or PC on exception return (corrupted stack?)'],
    nocp: [() => '协处理器没有使能（使用 FPU 前没有设置 CPACR？）', () => 'Coprocessor instruction with the coprocessor off (FPU not enabled in CPACR?)'],
    stkof: [() => '栈超出 MSPLIM / PSPLIM（栈溢出）', () => 'Stack limit overflow (MSPLIM / PSPLIM)'],
    unaligned: [() => '非对齐访问', () => 'Unaligned access trapped'],
    divbyzero: [() => '除以零', () => 'Division by zero'],
    vecttbl: [() => '读取向量表时总线错误', () => 'Bus error reading the vector table'],
    forced: [() => '由其他故障升级为 HardFault：对应的故障处理函数没有使能，或者无法执行',
        () => 'Escalated to HardFault: the handler of the original fault is disabled or could not run'],
    debugevt: [() => '调试事件（没有调试器时执行了 BKPT？）', () => 'Debug event while not halting (BKPT with no debugger?)'],
    null_call: [() => '调用了空函数指针（跳转到地址 0）', () => 'Call through a NULL function pointer'],
    thumb_clear: [f => `跳转到了偶数地址 ${hex(f.address)}（Thumb 位为 0）：函数指针错误，或者向量表里的地址最低位没有置 1`,
        f => `Branch to the even address ${hex(f.address)} (Thumb bit clear): bad function pointer, or a vector without bit 0 set`],
    pc_xn: [f => `PC ${hex(f.address)} 在不能执行代码的区域（外设 / 系统区）：跳转到了错误的地址`,
        f => `PC ${hex(f.address)} is in a region that cannot execute code: jump to a wrong address`],
    pc_no_memory: [f => `PC ${hex(f.address)} 指向不存在的地址：跳转到了错误的地址（函数指针或栈被破坏？）`,
        f => `PC ${hex(f.address)} points to no memory: jump to a wrong address (corrupted function pointer or stack?)`],
    wrong_arch: [f => `指令 ${hex(f.address)} 在这个内核上不存在：固件是按其他 Cortex-M 编译的？`,
        f => `Instruction ${hex(f.address)} does not exist on this core: code built for another Cortex-M?`],
    udf: [() => '执行了 UDF 指令（如 __builtin_trap()）', () => 'UDF instruction (e.g. __builtin_trap())'],
    unaligned_access: [f => `非对齐访问：${f.extra} 字节访问 ${hex(f.address)}（Cortex-M0 / M0+ 不支持非对齐访问，检查指针强制转换和 packed 结构体）`,
        f => `Unaligned ${f.extra}-byte access to ${hex(f.address)} (Cortex-M0 / M0+ cannot: check pointer casts and packed structs)`],
    no_memory_access: [f => `访问的地址 ${hex(f.address)} 不存在（空指针或野指针？）`,
        f => `Access to ${hex(f.address)}: no memory there (NULL or wild pointer?)`],
    peripheral_access: [f => `访问了外设区的 ${hex(f.address)}：保留地址，或者外设时钟没有打开`,
        f => `Access to ${hex(f.address)} in the peripheral region: a reserved address, or a peripheral whose clock is off`],
    read_only_write: [f => `写入 ${hex(f.address)}：这个地址能读，可能是只读区域（直接写了 Flash？）`,
        f => `Write to ${hex(f.address)}, which can be read: read-only memory (flash written directly?)`],
    frame_unreadable: [f => `压栈的寄存器在 ${hex(f.address)}，读不到（栈溢出？）`,
        f => `Stack frame at ${hex(f.address)} cannot be read (stack overflow?)`],
    frame_not_found: [() => '找不到压栈的寄存器：处理函数已经改动了 LR 和栈', () => 'Stack frame not found: the handler already changed LR and the stack'],
    not_at_entry: [() => '处理函数已经执行了一段，寄存器可能已被改动，结论仅供参考。调试时，或者目标正常运行时开启后台监测，会在故障发生的那一刻暂停，结果最准',
        () => 'Halted after the handler started: registers may have changed since the fault. While debugging, or with the background monitor armed, the target halts at the fault itself'],
    bad_initial_sp: [f => `向量表里的初始 SP 无效：${hex(f.address)}`, f => `Initial SP in the vector table is invalid: ${hex(f.address)}`],
    bad_vector: [f => `向量 ${f.extra}（${exceptionName(f.extra ?? 0, 'zh')}）无效：${hex(f.address)}，应为奇数并指向代码`,
        f => `Vector ${f.extra} (${exceptionName(f.extra ?? 0, 'en')}) is invalid: ${hex(f.address)}, must be odd and point to code`],
    bad_vector_table: [f => `向量表 ${hex(f.address)} 读不到`, f => `Vector table at ${hex(f.address)} cannot be read`],
    no_fault: [() => '内核当前不在故障处理中', () => 'The core is not in a fault handler'],
    stale_flags: [() => '故障状态寄存器里有之前的故障留下的标志（处理函数已经返回）', () => 'Fault status flags left from an earlier fault'],
};

export function findingText(f: FaultFinding, lang: Lang): string {
    const texts = TEXTS[f.code];
    return texts ? texts[lang === 'zh' ? 0 : 1](f, lang) : f.code;
}

/** Codes whose message is about the place in the code (shown on the PC's line) */
export function findings(report: FaultReport): FaultFinding[] {
    return report.findings.filter(f => f.code !== 'no_fault' || !report.fault);
}

export function faultTitle(report: FaultReport, lang: Lang): string {
    if (!report.fault) {
        return lang === 'zh' ? '没有故障' : 'No fault';
    }
    return exceptionName(report.exception, lang) + (report.lockup ? (lang === 'zh' ? '，内核锁死' : ', locked up') : '');
}

/** The finding that says the most: the first one that is not "forced" / "not_at_entry" */
export function mainFinding(report: FaultReport): FaultFinding | undefined {
    const list = findings(report);
    return list.find(f => !['forced', 'not_at_entry', 'stale_flags'].includes(f.code)) ?? list[0];
}

export interface SourceLocation {
    file: string;       // Absolute path as the ELF says
    line: number;       // 1-based, 0 = unknown
    func?: string;
    uri?: string;       // A link to it (file:// with #Lnn), when the file exists
}

export interface ReportContext {
    lang: Lang;
    device: string;
    pc?: SourceLocation;
    caller?: SourceLocation;     // From LR
    elf?: string;
    note?: string;               // Why there are no source lines
}

function cell(text: string): string {
    return text.replace(/\|/g, '\\|');
}

function where(loc: SourceLocation | undefined, lang: Lang): string {
    if (!loc) {
        return '';
    }
    const name = `${loc.file.split(/[\\/]/).pop()}:${loc.line || '?'}`;
    const link = loc.uri ? `[${name}](${loc.uri})` : '`' + name + '`';
    return (loc.func ? '`' + loc.func + '` ' + (lang === 'zh' ? '于 ' : 'at ') : '') + link;
}

export function reportMarkdown(report: FaultReport, ctx: ReportContext): string {
    const zh = ctx.lang === 'zh';
    const lines: string[] = [];
    lines.push(`# ${faultTitle(report, ctx.lang)}`);
    const source = report.source === 'gdb' ? (zh ? 'GDB 捕获' : 'caught by GDB')
        : report.source === 'monitor' ? (zh ? '后台监测捕获' : 'caught by the background monitor')
            : (zh ? '分析' : 'analysis');
    lines.push('', `${ctx.device} · ${source}${report.age !== undefined ? (zh ? ` · ${report.age} 秒前` : ` · ${report.age} s ago`) : ''}`);
    lines.push('', zh ? '## 结论' : '## Findings', '');
    for (const f of findings(report)) {
        lines.push(`- ${findingText(f, ctx.lang)}`);
    }
    if (report.frame) {
        lines.push('', zh ? '## 出错位置' : '## Location', '');
        if (ctx.pc) {
            lines.push(`- PC ${hex(report.frame.pc)}: ${where(ctx.pc, ctx.lang)}`);
        } else {
            lines.push(`- PC ${hex(report.frame.pc)}`);
        }
        if (ctx.caller) {
            lines.push(`- ${zh ? '调用处（LR）' : 'Called from (LR)'} ${hex(report.frame.lr)}: ${where(ctx.caller, ctx.lang)}`);
        } else {
            lines.push(`- LR ${hex(report.frame.lr)}`);
        }
        if (ctx.note) {
            lines.push('', `> ${ctx.note}`);
        }
        if (report.instruction) {
            lines.push('', (zh ? '出错的指令：' : 'Faulting instruction: ') + '`' + report.instruction + '`');
        }
        const fr = report.frame;
        lines.push('', zh ? '## 压栈的寄存器' : '## Stacked registers', '',
            '| | | | |', '|---|---|---|---|',
            `| r0 | ${hex(fr.r0)} | r1 | ${hex(fr.r1)} |`,
            `| r2 | ${hex(fr.r2)} | r3 | ${hex(fr.r3)} |`,
            `| r12 | ${hex(fr.r12)} | LR | ${hex(fr.lr)} |`,
            `| PC | ${hex(fr.pc)} | xPSR | ${hex(fr.xpsr)} |`,
            `| SP (${fr.psp ? 'PSP' : 'MSP'}) | ${hex(fr.sp)} | ${cell(zh ? '出错时在' : 'Faulted in')} | ${cell(exceptionName(fr.exception, ctx.lang))} |`);
    }
    if (report.status) {
        const s = report.status;
        lines.push('', zh ? '## 故障状态寄存器' : '## Fault status registers', '',
            '| | | | |', '|---|---|---|---|',
            `| CFSR | ${hex(s.cfsr)} | HFSR | ${hex(s.hfsr)} |`,
            `| MMFAR | ${hex(s.mmfar)} | BFAR | ${hex(s.bfar)} |`);
    }
    if (ctx.elf) {
        lines.push('', `ELF: \`${ctx.elf}\``);
    }
    return lines.join('\n') + '\n';
}

/** Parses "arm-none-eabi-addr2line -f -C -e x.elf a b" output: two lines per address */
export function parseAddr2line(output: string): Array<{ func?: string; file: string; line: number } | undefined> {
    const lines = output.replace(/\r/g, '').split('\n');
    const out: Array<{ func?: string; file: string; line: number } | undefined> = [];
    for (let i = 0; i + 1 < lines.length; i += 2) {
        const func = lines[i].trim();
        const m = /^(.*):(\d+|\?)(?: \(discriminator \d+\))?$/.exec(lines[i + 1].trim());
        if (!m || m[1] === '??') {
            out.push(undefined);
            continue;
        }
        out.push({ func: func && func !== '??' ? func : undefined, file: m[1], line: m[2] === '?' ? 0 : Number(m[2]) });
    }
    return out;
}

/**
 * Of files with the same name, the one whose path ends with the most of the
 * named one's directories (case aside: Windows builds), then the nearest to
 * the ELF (the most directories in common)
 */
export function bestMatch(files: string[], named: string[], elfDir: string): string | undefined {
    const split = (f: string) => f.replace(/\\/g, '/').split('/').filter(Boolean).map(p => p.toLowerCase());
    const want = named.filter(p => p !== '..').map(p => p.toLowerCase());
    const near = split(elfDir);
    let best: string | undefined;
    let bestScore = [-1, -1];
    for (const file of files) {
        const parts = split(file);
        let tail = 0;
        while (tail < want.length && tail < parts.length && parts[parts.length - 1 - tail] === want[want.length - 1 - tail]) {
            tail++;
        }
        let common = 0;
        while (common < near.length && common < parts.length && parts[common] === near[common]) {
            common++;
        }
        if (tail > bestScore[0] || (tail === bestScore[0] && common > bestScore[1])) {
            best = file;
            bestScore = [tail, common];
        }
    }
    return best;
}
