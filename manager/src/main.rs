use std::fs;
use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};

use gpui_kit::component::{
    button::Button,
    button::ButtonVariants as _,
    h_flex,
    input::{Input, InputState},
    slider::{Slider, SliderState, SliderValue},
    switch::Switch,
    v_flex, ActiveTheme as _,
};
use gpui_kit::{
    div, px, size, AppContext as _, AsyncApp, Context, Entity, IntoElement, ParentElement as _,
    Render, Styled as _, TaskExt as _, WeakEntity, Window, WindowBounds, WindowOptions,
};

const EMBEDDED_DLL: &[u8] =
    include_bytes!(concat!(env!("CARGO_MANIFEST_DIR"), "/../il2cpp_mod.dll"));
const EMBEDDED_MAPPER: &[u8] = include_bytes!(concat!(
    env!("CARGO_MANIFEST_DIR"),
    "/backend/map_dll_x64.exe"
));

#[derive(Clone)]
struct ModOptions {
    attack_speed_percent: i32,
    damage: String,
    health: String,
    global_attack: bool,
    full_map_damage: bool,
    skill_full: bool,
    instant_deploy: bool,
    skip_wave_delay: bool,
    max_deploy_cost: bool,
    objective_life: bool,
}

impl Default for ModOptions {
    fn default() -> Self {
        Self {
            attack_speed_percent: 100,
            damage: "1".to_string(),
            health: "1".to_string(),
            global_attack: false,
            full_map_damage: false,
            skill_full: false,
            instant_deploy: false,
            skip_wave_delay: false,
            max_deploy_cost: false,
            objective_life: false,
        }
    }
}

#[derive(Clone)]
struct DetectedGame {
    pid: u32,
    executable: Option<PathBuf>,
}

struct ManagerApp {
    detected_game: Option<DetectedGame>,
    game_path: Option<PathBuf>,
    attack_speed: Entity<SliderState>,
    damage: Entity<InputState>,
    health: Entity<InputState>,
    options: ModOptions,
    status: String,
}

impl ManagerApp {
    fn new(window: &mut Window, cx: &mut Context<Self>) -> Self {
        let (detected_game, detection_error) = match detect_arknights_process() {
            Ok(process) => (process, None),
            Err(error) => (None, Some(error)),
        };
        let saved_path = load_saved_game_path();
        let game_path = detected_game
            .as_ref()
            .and_then(|game| game.executable.clone())
            .or(saved_path);

        if let Some(path) = detected_game
            .as_ref()
            .and_then(|game| game.executable.as_ref())
        {
            let _ = save_game_path(path);
        }

        let options = game_path
            .as_ref()
            .and_then(|path| game_install_directory(path).ok())
            .map(|path| load_tools_ini(&path.join("tools.ini")))
            .unwrap_or_default();

        let mut app = Self {
            detected_game: detected_game.clone(),
            game_path,
            attack_speed: cx.new(|_| {
                SliderState::new()
                    .min(25.0)
                    .max(2000.0)
                    .step(25.0)
                    .default_value(options.attack_speed_percent as f32)
            }),
            damage: new_input(window, cx, &options.damage, "1–100000"),
            health: new_input(window, cx, &options.health, "1–100"),
            options,
            status: "正在检查 Arknights 进程…".to_string(),
        };

        match detected_game {
            Some(game) => {
                let Some(game_path) = app.game_path.clone() else {
                    app.status = format!(
                        "检测到 Arknights.exe（PID {}），但无法读取游戏路径。",
                        game.pid
                    );
                    return app;
                };
                let options = app.options.clone();
                app.start_pid_injection(game.pid, game_path, options, true, cx);
            }
            None => {
                app.status = if let Some(error) = detection_error {
                    format!("查找 Arknights.exe 失败：{error}")
                } else if app.game_path.is_some() {
                    "当前未检测到运行中的 Arknights.exe。可使用“安装并启动游戏”启动上次识别到的游戏路径。".to_string()
                } else {
                    "当前未检测到运行中的 Arknights.exe。启动游戏后重新打开管理器即可自动注入。"
                        .to_string()
                };
            }
        }

        app
    }

    fn read_settings(&self, cx: &Context<Self>) -> Result<ModOptions, String> {
        let damage_text = self.damage.read(cx).value().to_string();
        let health_text = self.health.read(cx).value().to_string();

        let attack_speed_percent = match self.attack_speed.read(cx).value() {
            SliderValue::Single(value) => value.round() as i32,
            SliderValue::Range(_, end) => end.round() as i32,
        };
        let damage = damage_text
            .trim()
            .parse::<i32>()
            .map_err(|_| "伤害倍率需要是 1 到 100000 的整数。".to_string())?;
        let health = health_text
            .trim()
            .parse::<i32>()
            .map_err(|_| "生命倍率需要是 1 到 100 的整数。".to_string())?;

        if !(25..=2000).contains(&attack_speed_percent) {
            return Err("攻速倍率范围是 0.25 到 20。".to_string());
        }
        if !(1..=100_000).contains(&damage) {
            return Err("伤害倍率范围是 1 到 100000。".to_string());
        }
        if !(1..=100).contains(&health) {
            return Err("生命倍率范围是 1 到 100。".to_string());
        }

        Ok(ModOptions {
            attack_speed_percent,
            damage: damage.to_string(),
            health: health.to_string(),
            ..self.options.clone()
        })
    }

    fn save_settings(&mut self, cx: &mut Context<Self>) {
        let options = match self.read_settings(cx) {
            Ok(options) => options,
            Err(error) => {
                self.status = error;
                cx.notify();
                return;
            }
        };

        let install_dir = match self.install_directory() {
            Ok(path) => path,
            Err(error) => {
                self.status = error;
                cx.notify();
                return;
            }
        };

        if let Err(error) = fs::create_dir_all(&install_dir)
            .and_then(|_| fs::write(install_dir.join("tools.ini"), build_tools_ini(&options)))
        {
            self.status = format!("保存配置失败：{error}");
        } else {
            self.status = format!("配置已保存到 {}", install_dir.join("tools.ini").display());
        }
        cx.notify();
    }

    fn install_and_launch(&mut self, cx: &mut Context<Self>) {
        let options = match self.read_settings(cx) {
            Ok(options) => options,
            Err(error) => {
                self.status = error;
                cx.notify();
                return;
            }
        };
        self.options = options.clone();

        let detected = match detect_arknights_process() {
            Ok(process) => process,
            Err(error) => {
                self.status = format!("查找游戏进程失败：{error}");
                cx.notify();
                return;
            }
        };

        self.detected_game = detected.clone();
        if let Some(game) = detected {
            if let Some(path) = &game.executable {
                self.game_path = Some(path.clone());
                let _ = save_game_path(path);
            }
            let game_path = match self.game_path.clone() {
                Some(path) => path,
                None => {
                    self.status = "检测到运行中的游戏，但无法取得游戏路径。".to_string();
                    cx.notify();
                    return;
                }
            };
            self.start_pid_injection(game.pid, game_path, options, true, cx);
            return;
        } else if let Some(game_path) = self.game_path.clone() {
            self.start_launch_injection(game_path, options, cx);
            return;
        } else {
            self.status = "尚未识别到游戏路径。请先启动一次 Arknights，再打开管理器。".to_string();
        }
        cx.notify();
    }

    fn install_directory(&self) -> Result<PathBuf, String> {
        let game_path = self
            .game_path
            .as_ref()
            .ok_or_else(|| "尚未识别到游戏路径。请先启动 Arknights。".to_string())?;
        game_install_directory(game_path)
    }

    fn start_pid_injection(
        &mut self,
        pid: u32,
        game_path: PathBuf,
        options: ModOptions,
        replace: bool,
        cx: &mut Context<Self>,
    ) {
        self.status = format!("正在通过 APC 向 PID {pid} 注入…");
        cx.spawn(
            async move |this: WeakEntity<ManagerApp>, cx: &mut AsyncApp| {
                let result = cx
                    .background_executor()
                    .spawn(async move { map_into_process(pid, &game_path, &options, replace) })
                    .await;
                let _ = this.update(cx, |app, cx| {
                    app.status = match result {
                        Ok(message) => format!("PID {pid} 注入完成。{message}"),
                        Err(error) => format!("PID {pid} 注入失败：{error}"),
                    };
                    cx.notify();
                });
            },
        )
        .detach();
        cx.notify();
    }

    fn start_launch_injection(
        &mut self,
        game_path: PathBuf,
        options: ModOptions,
        cx: &mut Context<Self>,
    ) {
        self.status = "正在启动 Arknights 并通过 APC 注入…".to_string();
        cx.spawn(
            async move |this: WeakEntity<ManagerApp>, cx: &mut AsyncApp| {
                let result = cx
                    .background_executor()
                    .spawn(async move { launch_and_map(&game_path, &options) })
                    .await;
                let _ = this.update(cx, |app, cx| {
                    app.status = match result {
                        Ok(message) => format!("游戏已启动。{message}"),
                        Err(error) => format!("启动游戏或注入失败：{error}"),
                    };
                    cx.notify();
                });
            },
        )
        .detach();
        cx.notify();
    }
}

impl Render for ManagerApp {
    fn render(&mut self, _: &mut Window, cx: &mut Context<Self>) -> impl IntoElement {
        let install_path = self
            .install_directory()
            .map(|path| path.display().to_string())
            .unwrap_or_else(|_| "等待识别游戏路径".to_string());

        div()
            .size_full()
            .bg(cx.theme().background)
            .text_color(cx.theme().foreground)
            .child(
                v_flex()
                    .size_full()
                    .gap_4()
                    .p_5()
                    .child(
                        v_flex()
                            .gap_1()
                            .child(div().text_xl().child("方舟 Mod 管理器"))
                            .child(
                                div()
                                    .text_sm()
                                    .text_color(cx.theme().muted_foreground)
                                    .child("自动识别运行中的 Arknights.exe 并注入内置 Mod"),
                            ),
                    )
                    .child(self.render_paths(cx))
                    .child(self.render_options(cx))
                    .child(
                        v_flex()
                            .gap_2()
                            .p_3()
                            .border_1()
                            .border_color(cx.theme().border)
                            .rounded(cx.theme().radius)
                            .child(
                                div()
                                    .text_sm()
                                    .text_color(cx.theme().muted_foreground)
                                    .child(format!("安装目录  {install_path}")),
                            )
                            .child(div().text_sm().child(self.status.clone())),
                    )
                    .child(
                        h_flex()
                            .justify_end()
                            .gap_2()
                            .child(
                                Button::new("save-config")
                                    .outline()
                                    .label("保存配置")
                                    .on_click(cx.listener(|this, _, _, cx| this.save_settings(cx))),
                            )
                            .child(
                                Button::new("install-launch")
                                    .primary()
                                    .label("安装并启动游戏")
                                    .on_click(
                                        cx.listener(|this, _, _, cx| this.install_and_launch(cx)),
                                    ),
                            ),
                    ),
            )
    }
}

impl ManagerApp {
    fn render_paths(&self, cx: &mut Context<Self>) -> impl IntoElement {
        let process_status = match (&self.detected_game, &self.game_path) {
            (Some(game), Some(path)) => format!("运行中 · PID {} · {}", game.pid, path.display()),
            (Some(game), None) => format!("运行中 · PID {} · 游戏路径不可用", game.pid),
            (None, Some(path)) => format!("当前未运行 · 上次识别路径 {}", path.display()),
            (None, None) => "当前未检测到 Arknights.exe".to_string(),
        };

        v_flex()
            .gap_3()
            .p_4()
            .border_1()
            .border_color(cx.theme().border)
            .rounded(cx.theme().radius)
            .child(div().text_lg().child("游戏与文件"))
            .child(div().text_sm().child(process_status))
            .child(
                div()
                    .text_xs()
                    .text_color(cx.theme().muted_foreground)
                    .child("Mod DLL 与手动映射器由管理器内置并自动部署。"),
            )
    }

    fn render_options(&mut self, cx: &mut Context<Self>) -> impl IntoElement {
        v_flex()
            .gap_3()
            .p_4()
            .border_1()
            .border_color(cx.theme().border)
            .rounded(cx.theme().radius)
            .child(div().text_lg().child("功能配置"))
            .child(
                div()
                    .text_sm()
                    .text_color(cx.theme().muted_foreground)
                    .child("配置在启动注入时读取。"),
            )
            .child(self.attack_speed_row(cx))
            .child(
                h_flex()
                    .gap_3()
                    .child(self.numeric_row("伤害倍率", &self.damage, "x", cx))
                    .child(self.numeric_row("生命倍率", &self.health, "x", cx)),
            )
            .child(
                h_flex()
                    .gap_4()
                    .child(
                        v_flex()
                            .gap_3()
                            .child(self.toggle("全图攻击", "global-attack", 0, cx))
                            .child(self.toggle("全图伤害", "full-map-damage", 1, cx))
                            .child(self.toggle("技能保持满技力", "skill-full", 2, cx))
                            .child(self.toggle("部署冷却归零", "instant-deploy", 3, cx)),
                    )
                    .child(
                        v_flex()
                            .gap_3()
                            .child(self.toggle("消除波次等待", "skip-wave-delay", 4, cx))
                            .child(self.toggle("部署费用保持最大", "max-deploy-cost", 5, cx))
                            .child(self.toggle("关卡目标生命值设为 999", "objective-life", 6, cx)),
                    ),
            )
    }

    fn attack_speed_row(&self, cx: &mut Context<Self>) -> impl IntoElement {
        let percent = match self.attack_speed.read(cx).value() {
            SliderValue::Single(value) => value,
            SliderValue::Range(_, end) => end,
        };

        v_flex()
            .gap_1()
            .child(
                h_flex()
                    .justify_between()
                    .items_center()
                    .child(div().text_sm().child("攻速倍率"))
                    .child(div().text_sm().child(format!("{:.2}×", percent / 100.0))),
            )
            .child(
                Slider::new(&self.attack_speed)
                    .accessibility_label("攻速倍率")
                    .w_full(),
            )
            .child(
                div()
                    .text_xs()
                    .text_color(cx.theme().muted_foreground)
                    .child("0.25× — 20×"),
            )
    }

    fn numeric_row(
        &self,
        label: &'static str,
        state: &Entity<InputState>,
        suffix: &'static str,
        cx: &mut Context<Self>,
    ) -> impl IntoElement {
        v_flex()
            .flex_grow_1()
            .gap_1()
            .child(div().text_sm().child(label))
            .child(
                h_flex()
                    .items_center()
                    .gap_2()
                    .child(Input::new(state).flex_grow_1())
                    .child(suffix),
            )
            .child(
                div()
                    .text_xs()
                    .text_color(cx.theme().muted_foreground)
                    .child(match label {
                        "伤害倍率" => "1–100000",
                        _ => "1–100",
                    }),
            )
    }

    fn toggle(
        &mut self,
        label: &'static str,
        id: &'static str,
        index: u8,
        cx: &mut Context<Self>,
    ) -> impl IntoElement {
        let enabled = match index {
            0 => self.options.global_attack,
            1 => self.options.full_map_damage,
            2 => self.options.skill_full,
            3 => self.options.instant_deploy,
            4 => self.options.skip_wave_delay,
            5 => self.options.max_deploy_cost,
            _ => self.options.objective_life,
        };

        Switch::new(id)
            .label(label)
            .checked(enabled)
            .on_change(cx.listener(move |this, value, _, cx| {
                match index {
                    0 => this.options.global_attack = *value,
                    1 => this.options.full_map_damage = *value,
                    2 => this.options.skill_full = *value,
                    3 => this.options.instant_deploy = *value,
                    4 => this.options.skip_wave_delay = *value,
                    5 => this.options.max_deploy_cost = *value,
                    _ => this.options.objective_life = *value,
                }
                cx.notify();
            }))
    }
}

fn new_input(
    window: &mut Window,
    cx: &mut Context<ManagerApp>,
    initial_value: &str,
    placeholder: &str,
) -> Entity<InputState> {
    cx.new(|cx| {
        InputState::new(window, cx)
            .placeholder(placeholder)
            .default_value(initial_value.to_string())
    })
}

fn game_install_directory(game_path: &Path) -> Result<PathBuf, String> {
    let game_dir = game_path
        .parent()
        .ok_or_else(|| "无法从游戏程序路径读取游戏目录。".to_string())?;
    Ok(game_dir.join("il2cpp-mod"))
}

fn app_data_directory() -> Result<PathBuf, String> {
    let local_app_data = std::env::var_os("LOCALAPPDATA")
        .ok_or_else(|| "无法读取 Windows LOCALAPPDATA 目录。".to_string())?;
    Ok(PathBuf::from(local_app_data).join("ArkModManager"))
}

fn save_game_path(game_path: &Path) -> Result<(), String> {
    let app_data = app_data_directory()?;
    fs::create_dir_all(&app_data).map_err(|error| format!("创建管理器数据目录失败：{error}"))?;
    fs::write(
        app_data.join("game-path.txt"),
        game_path.as_os_str().to_string_lossy().as_bytes(),
    )
    .map_err(|error| format!("保存游戏路径失败：{error}"))
}

fn load_saved_game_path() -> Option<PathBuf> {
    let path_file = app_data_directory().ok()?.join("game-path.txt");
    let path = PathBuf::from(fs::read_to_string(path_file).ok()?.trim());
    path.is_file().then_some(path)
}

fn write_embedded_if_changed(path: &Path, embedded: &[u8]) -> std::io::Result<()> {
    if fs::read(path)
        .map(|existing| existing == embedded)
        .unwrap_or(false)
    {
        return Ok(());
    }
    fs::write(path, embedded)
}

fn prepare_install(
    game_path: &Path,
    options: &ModOptions,
) -> Result<(PathBuf, PathBuf, PathBuf), String> {
    let install_dir = game_install_directory(game_path)?;
    let backend_dir = app_data_directory()?.join("backend");
    let mapper_path = backend_dir.join("map_dll_x64.exe");
    let dll_path = install_dir.join("il2cpp_mod.dll");

    fs::create_dir_all(&install_dir).map_err(|error| format!("创建 Mod 目录失败：{error}"))?;
    fs::create_dir_all(&backend_dir).map_err(|error| format!("创建映射器目录失败：{error}"))?;
    write_embedded_if_changed(&mapper_path, EMBEDDED_MAPPER)
        .map_err(|error| format!("部署内置映射器失败：{error}"))?;
    write_embedded_if_changed(&dll_path, EMBEDDED_DLL)
        .map_err(|error| format!("部署内置 Mod DLL 失败：{error}"))?;
    fs::write(install_dir.join("tools.ini"), build_tools_ini(options))
        .map_err(|error| format!("写入功能配置失败：{error}"))?;

    Ok((install_dir, dll_path, mapper_path))
}

fn map_into_process(
    pid: u32,
    game_path: &Path,
    options: &ModOptions,
    replace: bool,
) -> Result<String, String> {
    let (install_dir, dll_path, mapper_path) = prepare_install(game_path, options)?;
    let mut command = Command::new(mapper_path);
    command
        .arg("--dll")
        .arg(dll_path)
        .arg("--pid")
        .arg(pid.to_string())
        .arg("--delay")
        .arg("1200")
        .arg("--exec")
        .arg("dllmain")
        .arg("--apc")
        .arg("-v")
        .current_dir(&install_dir)
        .env("IL2CPP_MOD_DIR", &install_dir);
    if replace {
        command.arg("--replace");
    }
    run_mapper(command, game_path, pid)
}

fn launch_and_map(game_path: &Path, options: &ModOptions) -> Result<String, String> {
    let (install_dir, dll_path, mapper_path) = prepare_install(game_path, options)?;
    let mut command = Command::new(mapper_path);
    command
        .arg("--dll")
        .arg(dll_path)
        .arg("--launch")
        .arg(game_path)
        .arg("--delay")
        .arg("1200")
        .arg("--exec")
        .arg("dllmain")
        .arg("--apc")
        .arg("-v")
        .current_dir(&install_dir)
        .env("IL2CPP_MOD_DIR", &install_dir);
    run_mapper(command, game_path, 0)
}

fn run_mapper(mut command: Command, game_path: &Path, pid: u32) -> Result<String, String> {
    let stamp = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .map(|duration| duration.as_millis())
        .unwrap_or(0);
    let log_path = std::env::temp_dir().join(format!(
        "ark-mod-manager-mapper-{}-{stamp}.log",
        std::process::id()
    ));
    let log =
        fs::File::create(&log_path).map_err(|error| format!("创建映射器日志失败：{error}"))?;
    let log_err = log
        .try_clone()
        .map_err(|error| format!("复制映射器日志句柄失败：{error}"))?;

    #[cfg(windows)]
    {
        use std::os::windows::process::CommandExt;
        command.creation_flags(0x0800_0000);
    }

    let mut child = command
        .stdin(Stdio::null())
        .stdout(Stdio::from(log))
        .stderr(Stdio::from(log_err))
        .spawn()
        .map_err(|error| format!("启动内置映射器失败：{error}"))?;
    let status = wait_for_mapper(&mut child, 60_000)?;
    let details = tail(&fs::read_to_string(&log_path).unwrap_or_default(), 4_000);

    if status.success() {
        let target = if pid == 0 {
            game_path.display().to_string()
        } else {
            format!("PID {pid}")
        };
        Ok(if details.is_empty() {
            format!("映射器已通过 APC 完成对 {target} 的注入。")
        } else {
            format!("映射器已通过 APC 完成对 {target} 的注入。{details}")
        })
    } else {
        let code = status
            .code()
            .map(|value| value.to_string())
            .unwrap_or_else(|| "未知".to_string());
        Err(if details.is_empty() {
            format!("映射器退出码 {code}，没有返回详细信息。")
        } else {
            format!("映射器退出码 {code}：{details}")
        })
    }
}

#[cfg(windows)]
fn wait_for_mapper(
    child: &mut std::process::Child,
    timeout_ms: u32,
) -> Result<std::process::ExitStatus, String> {
    use std::ffi::c_void;
    use std::os::windows::io::AsRawHandle;

    const WAIT_TIMEOUT: u32 = 0x0000_0102;

    #[link(name = "kernel32")]
    extern "system" {
        fn WaitForSingleObject(handle: *mut c_void, milliseconds: u32) -> u32;
        fn TerminateProcess(handle: *mut c_void, exit_code: u32) -> i32;
    }

    let handle = child.as_raw_handle() as *mut c_void;
    let result = unsafe { WaitForSingleObject(handle, timeout_ms) };
    if result == WAIT_TIMEOUT {
        unsafe {
            TerminateProcess(handle, 1);
        }
        let _ = child.wait();
        return Err(format!(
            "映射器在 {} 秒内未完成，已终止。APC 注入需要目标线程进入可警告等待。",
            timeout_ms / 1000
        ));
    }
    if result != 0 {
        let _ = child.kill();
        let _ = child.wait();
        return Err(format!(
            "等待映射器失败（WaitForSingleObject 返回 0x{result:08X}）。"
        ));
    }
    child
        .wait()
        .map_err(|error| format!("读取映射器退出状态失败：{error}"))
}

#[cfg(not(windows))]
fn wait_for_mapper(
    child: &mut std::process::Child,
    _: u32,
) -> Result<std::process::ExitStatus, String> {
    child
        .wait()
        .map_err(|error| format!("读取映射器退出状态失败：{error}"))
}

fn tail(text: &str, max_chars: usize) -> String {
    let text = text.trim();
    let chars: Vec<char> = text.chars().collect();
    if chars.len() <= max_chars {
        text.to_string()
    } else {
        chars[chars.len() - max_chars..].iter().collect()
    }
}

fn load_tools_ini(path: &Path) -> ModOptions {
    fs::read_to_string(path)
        .map(|contents| parse_tools_ini(&contents))
        .unwrap_or_default()
}

fn parse_tools_ini(contents: &str) -> ModOptions {
    let mut options = ModOptions::default();
    for line in contents.lines() {
        let Some((key, value)) = line.trim().split_once('=') else {
            continue;
        };
        let value = value.trim();
        match key.trim() {
            "combat.attack_speed_percent" => {
                if let Ok(value) = value.parse::<i32>() {
                    if (25..=2000).contains(&value) {
                        options.attack_speed_percent = value;
                    }
                }
            }
            "combat.damage_multiplier" => {
                if let Ok(value) = value.parse::<i32>() {
                    if (1..=100_000).contains(&value) {
                        options.damage = value.to_string();
                    }
                }
            }
            "combat.hp_multiplier" => {
                if let Ok(value) = value.parse::<i32>() {
                    if (1..=100).contains(&value) {
                        options.health = value.to_string();
                    }
                }
            }
            "combat.global_attack" => options.global_attack = parse_bool(value),
            "combat.full_map_damage" => options.full_map_damage = parse_bool(value),
            "combat.skill_full" => options.skill_full = parse_bool(value),
            "combat.instant_deploy" => options.instant_deploy = parse_bool(value),
            "combat.skip_wave_delay" => options.skip_wave_delay = parse_bool(value),
            "combat.max_deploy_cost" => options.max_deploy_cost = parse_bool(value),
            "combat.objective_life" => options.objective_life = parse_bool(value),
            _ => {}
        }
    }
    options
}

fn parse_bool(value: &str) -> bool {
    matches!(
        value.trim().to_ascii_lowercase().as_str(),
        "1" | "true" | "yes" | "on"
    )
}

fn build_tools_ini(options: &ModOptions) -> String {
    format!(
        concat!(
            "combat.attack_speed_percent={}\n",
            "combat.damage_multiplier={}\n",
            "combat.hp_multiplier={}\n",
            "combat.global_attack={}\n",
            "combat.full_map_damage={}\n",
            "combat.skill_full={}\n",
            "combat.instant_deploy={}\n",
            "combat.skip_wave_delay={}\n",
            "combat.max_deploy_cost={}\n",
            "combat.objective_life={}\n"
        ),
        options.attack_speed_percent,
        options.damage,
        options.health,
        bool_value(options.global_attack),
        bool_value(options.full_map_damage),
        bool_value(options.skill_full),
        bool_value(options.instant_deploy),
        bool_value(options.skip_wave_delay),
        bool_value(options.max_deploy_cost),
        bool_value(options.objective_life),
    )
}

fn bool_value(enabled: bool) -> u8 {
    if enabled {
        1
    } else {
        0
    }
}

#[cfg(windows)]
fn detect_arknights_process() -> Result<Option<DetectedGame>, String> {
    use std::ffi::{c_void, OsString};
    use std::mem::{size_of, zeroed};
    use std::os::windows::ffi::OsStringExt;

    type Handle = *mut c_void;
    const INVALID_HANDLE_VALUE: Handle = -1isize as Handle;
    const TH32CS_SNAPPROCESS: u32 = 0x0000_0002;
    const PROCESS_QUERY_LIMITED_INFORMATION: u32 = 0x1000;

    #[repr(C)]
    struct ProcessEntry32W {
        size: u32,
        usage: u32,
        process_id: u32,
        default_heap_id: usize,
        module_id: u32,
        threads: u32,
        parent_process_id: u32,
        priority_class_base: i32,
        flags: u32,
        executable_file: [u16; 260],
    }

    #[link(name = "kernel32")]
    extern "system" {
        fn CreateToolhelp32Snapshot(flags: u32, process_id: u32) -> Handle;
        fn Process32FirstW(snapshot: Handle, entry: *mut ProcessEntry32W) -> i32;
        fn Process32NextW(snapshot: Handle, entry: *mut ProcessEntry32W) -> i32;
        fn OpenProcess(access: u32, inherit_handle: i32, process_id: u32) -> Handle;
        fn QueryFullProcessImageNameW(
            process: Handle,
            flags: u32,
            image_name: *mut u16,
            size: *mut u32,
        ) -> i32;
        fn CloseHandle(handle: Handle) -> i32;
    }

    unsafe fn executable_path(process_id: u32) -> Option<PathBuf> {
        let process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, 0, process_id);
        if process.is_null() {
            return None;
        }

        let mut buffer = [0u16; 32_768];
        let mut length = buffer.len() as u32;
        let succeeded = QueryFullProcessImageNameW(process, 0, buffer.as_mut_ptr(), &mut length);
        CloseHandle(process);
        if succeeded == 0 || length == 0 {
            return None;
        }
        Some(PathBuf::from(OsString::from_wide(
            &buffer[..length as usize],
        )))
    }

    unsafe {
        let snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if snapshot == INVALID_HANDLE_VALUE {
            return Err("无法创建 Windows 进程快照。".to_string());
        }

        let mut entry: ProcessEntry32W = zeroed();
        entry.size = size_of::<ProcessEntry32W>() as u32;
        let mut has_entry = Process32FirstW(snapshot, &mut entry) != 0;
        while has_entry {
            let name_length = entry
                .executable_file
                .iter()
                .position(|character| *character == 0)
                .unwrap_or(entry.executable_file.len());
            let name = String::from_utf16_lossy(&entry.executable_file[..name_length]);
            if name.eq_ignore_ascii_case("Arknights.exe") {
                let detected = DetectedGame {
                    pid: entry.process_id,
                    executable: executable_path(entry.process_id),
                };
                CloseHandle(snapshot);
                return Ok(Some(detected));
            }
            has_entry = Process32NextW(snapshot, &mut entry) != 0;
        }
        CloseHandle(snapshot);
    }

    Ok(None)
}

#[cfg(not(windows))]
fn detect_arknights_process() -> Result<Option<DetectedGame>, String> {
    Ok(None)
}

fn main() {
    gpui_kit::application()
        .with_assets(gpui_kit::assets::Assets)
        .run(|cx| {
            gpui_kit::init(cx);
            let options = WindowOptions {
                window_bounds: Some(WindowBounds::centered(
                    None,
                    size(px(1120.0), px(900.0)),
                    cx,
                )),
                window_min_size: Some(size(px(980.0), px(760.0))),
                ..WindowOptions::default()
            };
            gpui_kit::open_window(options, cx, |window, cx| {
                cx.new(|cx| ManagerApp::new(window, cx))
            })
            .detach_and_log_err(cx);
        });
}

#[cfg(test)]
mod tests {
    use super::{build_tools_ini, parse_tools_ini, ModOptions};

    #[test]
    fn generated_config_uses_runtime_keys_and_values() {
        let options = ModOptions {
            attack_speed_percent: 125,
            damage: "100000".to_string(),
            health: "100".to_string(),
            global_attack: true,
            full_map_damage: false,
            skill_full: true,
            instant_deploy: true,
            skip_wave_delay: false,
            max_deploy_cost: true,
            objective_life: false,
        };

        let config = build_tools_ini(&options);
        assert!(config.contains("combat.attack_speed_percent=125\n"));
        assert!(config.contains("combat.damage_multiplier=100000\n"));
        assert!(config.contains("combat.hp_multiplier=100\n"));
        assert!(config.contains("combat.global_attack=1\n"));
        assert!(config.contains("combat.full_map_damage=0\n"));
        assert!(config.contains("combat.skill_full=1\n"));
        assert!(config.contains("combat.objective_life=0\n"));
    }

    #[test]
    fn existing_config_is_loaded_for_startup_injection() {
        let options = parse_tools_ini(
            "combat.attack_speed_percent=750\n\
             combat.damage_multiplier=5000\n\
             combat.hp_multiplier=50\n\
             combat.global_attack=1\n\
             combat.full_map_damage=0\n\
             combat.skill_full=true\n\
             combat.instant_deploy=1\n\
             combat.skip_wave_delay=0\n\
             combat.max_deploy_cost=1\n\
             combat.objective_life=0\n",
        );

        assert_eq!(options.attack_speed_percent, 750);
        assert_eq!(options.damage, "5000");
        assert_eq!(options.health, "50");
        assert!(options.global_attack);
        assert!(!options.full_map_damage);
        assert!(options.skill_full);
        assert!(options.instant_deploy);
        assert!(!options.skip_wave_delay);
        assert!(options.max_deploy_cost);
        assert!(!options.objective_life);
    }
}
