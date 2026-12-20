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
    div, px, size, AppContext as _, Context, Entity, IntoElement, ParentElement as _, Render,
    Styled as _, TaskExt as _, Window, WindowBounds, WindowOptions,
};

#[derive(Clone, Copy)]
enum FileKind {
    Executable,
    DynamicLibrary,
}

#[derive(Clone, Default)]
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

struct ManagerApp {
    game_path: Entity<InputState>,
    dll_path: Entity<InputState>,
    mapper_path: Entity<InputState>,
    attack_speed: Entity<SliderState>,
    damage: Entity<InputState>,
    health: Entity<InputState>,
    options: ModOptions,
    status: String,
}

impl ManagerApp {
    fn new(window: &mut Window, cx: &mut Context<Self>) -> Self {
        let root = Path::new(env!("CARGO_MANIFEST_DIR"))
            .parent()
            .unwrap_or_else(|| Path::new("."));
        let default_dll = root.join("il2cpp_mod.dll");
        let bundled_mapper = Path::new(r"E:\manual-mapper-v1.0\map_dll_x64.exe");
        let mapper = if bundled_mapper.is_file() {
            bundled_mapper.to_path_buf()
        } else {
            PathBuf::new()
        };

        Self {
            game_path: new_input(window, cx, "", "选择游戏的 Arknights.exe"),
            dll_path: new_input(
                window,
                cx,
                &default_dll.to_string_lossy(),
                "选择已编译的 il2cpp_mod.dll",
            ),
            mapper_path: new_input(
                window,
                cx,
                &mapper.to_string_lossy(),
                "选择 map_dll_x64.exe",
            ),
            attack_speed: cx.new(|_| {
                SliderState::new()
                    .min(25.0)
                    .max(2000.0)
                    .step(25.0)
                    .default_value(100.0)
            }),
            damage: new_input(window, cx, "1", "1–100000"),
            health: new_input(window, cx, "1", "1–100"),
            options: ModOptions::default(),
            status: "选择游戏程序和映射器，然后配置功能。".to_string(),
        }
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

        let install_dir = match self.install_directory(cx) {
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
        let game_path = match existing_file(&self.game_path.read(cx).value(), "游戏程序") {
            Ok(path) => path,
            Err(error) => {
                self.status = error;
                cx.notify();
                return;
            }
        };
        let dll_path = match existing_file(&self.dll_path.read(cx).value(), "Mod DLL") {
            Ok(path) => path,
            Err(error) => {
                self.status = error;
                cx.notify();
                return;
            }
        };
        let mapper_path = match existing_file(&self.mapper_path.read(cx).value(), "映射器") {
            Ok(path) => path,
            Err(error) => {
                self.status = error;
                cx.notify();
                return;
            }
        };
        let install_dir = match self.install_directory(cx) {
            Ok(path) => path,
            Err(error) => {
                self.status = error;
                cx.notify();
                return;
            }
        };

        let installed_dll = install_dir.join("il2cpp_mod.dll");
        let config_path = install_dir.join("tools.ini");
        let install_result = fs::create_dir_all(&install_dir)
            .and_then(|_| fs::copy(&dll_path, &installed_dll).map(|_| ()))
            .and_then(|_| fs::write(&config_path, build_tools_ini(&options)));

        if let Err(error) = install_result {
            self.status = format!("安装文件失败：{error}");
            cx.notify();
            return;
        }

        let mut command = Command::new(&mapper_path);
        command
            .arg("--dll")
            .arg(&installed_dll)
            .arg("--launch")
            .arg(&game_path)
            .arg("--delay")
            .arg("1200")
            .arg("--exec")
            .arg("dllmain")
            .arg("--tls")
            .arg("-v")
            .current_dir(&install_dir)
            .env("IL2CPP_MOD_DIR", &install_dir)
            .stdin(Stdio::null())
            .stdout(Stdio::inherit())
            .stderr(Stdio::inherit());

        #[cfg(windows)]
        {
            use std::os::windows::process::CommandExt;
            command.creation_flags(0x0000_0010);
        }

        match command.spawn() {
            Ok(_) => {
                self.status = format!(
                    "文件已安装到 {}。映射器已启动，请在新控制台查看结果。",
                    install_dir.display()
                );
            }
            Err(error) => {
                self.status = format!("启动映射器失败：{error}");
            }
        }
        cx.notify();
    }

    fn install_directory(&self, cx: &Context<Self>) -> Result<PathBuf, String> {
        let game_path = existing_file(&self.game_path.read(cx).value(), "游戏程序")?;
        let game_dir = game_path
            .parent()
            .ok_or_else(|| "无法从游戏程序路径读取游戏目录。".to_string())?;
        Ok(game_dir.join("il2cpp-mod"))
    }
}

impl Render for ManagerApp {
    fn render(&mut self, _: &mut Window, cx: &mut Context<Self>) -> impl IntoElement {
        let install_path = self
            .install_directory(cx)
            .map(|path| path.display().to_string())
            .unwrap_or_else(|_| "选择游戏程序后自动生成".to_string());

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
                                    .child("安装配置并通过手动映射器启动游戏"),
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
        v_flex()
            .gap_3()
            .p_4()
            .border_1()
            .border_color(cx.theme().border)
            .rounded(cx.theme().radius)
            .child(div().text_lg().child("游戏与文件"))
            .child(self.path_row("游戏程序", &self.game_path, FileKind::Executable, cx))
            .child(self.path_row("Mod DLL", &self.dll_path, FileKind::DynamicLibrary, cx))
            .child(self.path_row("手动映射器", &self.mapper_path, FileKind::Executable, cx))
    }

    fn path_row(
        &self,
        label: &'static str,
        state: &Entity<InputState>,
        kind: FileKind,
        cx: &mut Context<Self>,
    ) -> impl IntoElement {
        let state = state.clone();
        let browse = Button::new(format!("browse-{label}"))
            .outline()
            .label("浏览…")
            .on_click(cx.listener(move |this, _, window, cx| {
                if let Some(path) = choose_file(kind) {
                    let value = path.to_string_lossy().to_string();
                    let input = cx.new(|cx| InputState::new(window, cx).default_value(value));
                    match label {
                        "游戏程序" => this.game_path = input,
                        "Mod DLL" => this.dll_path = input,
                        _ => this.mapper_path = input,
                    }
                    cx.notify();
                }
            }));

        h_flex()
            .items_center()
            .gap_3()
            .child(div().w_24().text_sm().child(label))
            .child(Input::new(&state).cleanable(true).flex_grow_1())
            .child(browse)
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

fn existing_file(value: &str, label: &str) -> Result<PathBuf, String> {
    let path = PathBuf::from(value.trim());
    if path.is_file() {
        Ok(path)
    } else {
        Err(format!("请先选择有效的{label}路径。"))
    }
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
fn choose_file(kind: FileKind) -> Option<PathBuf> {
    use std::ffi::OsString;
    use std::mem::size_of;
    use std::os::windows::ffi::OsStringExt;
    use std::ptr;

    #[repr(C)]
    struct OpenFileNameW {
        struct_size: u32,
        owner: *mut std::ffi::c_void,
        instance: *mut std::ffi::c_void,
        filter: *const u16,
        custom_filter: *mut u16,
        max_custom_filter: u32,
        filter_index: u32,
        file: *mut u16,
        max_file: u32,
        file_title: *mut u16,
        max_file_title: u32,
        initial_dir: *const u16,
        title: *const u16,
        flags: u32,
        file_offset: u16,
        file_extension: u16,
        default_extension: *const u16,
        custom_data: isize,
        hook: *mut std::ffi::c_void,
        template_name: *const u16,
        reserved: *mut std::ffi::c_void,
        reserved_value: u32,
        extended_flags: u32,
    }

    #[link(name = "comdlg32")]
    extern "system" {
        fn GetOpenFileNameW(dialog: *mut OpenFileNameW) -> i32;
    }

    let filter: Vec<u16> = match kind {
        FileKind::Executable => "Windows 程序 (*.exe)\0*.exe\0所有文件 (*.*)\0*.*\0\0"
            .encode_utf16()
            .collect(),
        FileKind::DynamicLibrary => "动态库 (*.dll)\0*.dll\0所有文件 (*.*)\0*.*\0\0"
            .encode_utf16()
            .collect(),
    };
    let mut file = [0u16; 32_768];
    let mut dialog: OpenFileNameW = unsafe { std::mem::zeroed() };
    dialog.struct_size = size_of::<OpenFileNameW>() as u32;
    dialog.owner = ptr::null_mut();
    dialog.filter = filter.as_ptr();
    dialog.file = file.as_mut_ptr();
    dialog.max_file = file.len() as u32;
    dialog.flags = 0x0000_0008 | 0x0000_0800 | 0x0000_1000;

    let selected = unsafe { GetOpenFileNameW(&mut dialog) };
    if selected == 0 {
        return None;
    }

    let length = file.iter().position(|unit| *unit == 0)?;
    Some(PathBuf::from(OsString::from_wide(&file[..length])))
}

#[cfg(not(windows))]
fn choose_file(_: FileKind) -> Option<PathBuf> {
    None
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
    use super::{build_tools_ini, ModOptions};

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
}
