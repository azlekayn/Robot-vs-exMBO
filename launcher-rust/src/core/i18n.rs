//! The 15 launcher languages: text lookup, language detection and small helpers.

use std::collections::HashMap;
use std::sync::OnceLock;

use serde::Deserialize;

use super::platform;

/// Launcher languages, in the order the interface lists them.
pub const LANGS: [&str; 15] = [
    "en", "ru", "ar", "es", "pt", "fr", "de", "it", "pl", "cs", "tr", "zh", "ja", "ko", "id",
];

/// Suffix marking a warning line; it is not translated.
const WARN: &str = "  ⚠";

/// A language code from [`LANGS`].
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct Lang(pub &'static str);

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Region {
    Americas,
    Europe,
    Asia,
}

#[derive(Deserialize, Default)]
struct Trophies {
    #[serde(default)]
    ui: HashMap<String, HashMap<String, String>>,
}

#[derive(Deserialize, Default)]
struct Table {
    #[serde(default)]
    keys: Vec<String>,
    #[serde(default)]
    translations: HashMap<String, Vec<String>>,
    #[serde(default)]
    extra: HashMap<String, HashMap<String, String>>,
    #[serde(default)]
    ru: HashMap<String, String>,
    #[serde(default)]
    windows_languages: HashMap<String, String>,
    #[serde(default)]
    trophies: Trophies,
    #[serde(skip)]
    index: HashMap<String, usize>,
}

fn table() -> &'static Table {
    static TABLE: OnceLock<Table> = OnceLock::new();
    TABLE.get_or_init(|| {
        let mut table: Table =
            serde_json::from_str(include_str!("../../assets/i18n.json")).unwrap_or_default();
        table.index = table
            .keys
            .iter()
            .enumerate()
            .map(|(i, key)| (key.clone(), i))
            .collect();
        table
    })
}

/// Same order as the Python table: the extra texts win over the positional ones.
fn lookup(lang: &str, en: &str) -> Option<String> {
    let table = table();
    if lang == "ru" {
        return table.ru.get(en).cloned();
    }
    let extra = table.extra.get(lang).and_then(|extra| extra.get(en));
    let positional = || {
        let position = *table.index.get(en)?;
        table.translations.get(lang)?.get(position)
    };
    extra
        .filter(|text| !text.is_empty())
        .or_else(|| positional().filter(|text| !text.is_empty()))
        .cloned()
}

/// Rust-only UI strings absent from the Python tables, as (English, [(language, text)]). Other
/// languages fall back to English: a translator gap to fill.
static UI_EXTRA: &[(&str, &[(&str, &str)])] = &[
    // First-run preparation: structured progress from run.py.
    (
        "Preparing… {}%",
        &[
            ("zh", "正在准备… {}%"),
            ("pt", "Preparando… {}%"),
            ("es", "Preparando… {}%"),
            ("pl", "Przygotowywanie… {}%"),
            ("ru", "Подготовка… {}%"),
            ("cs", "Příprava… {}%"),
        ],
    ),
    (
        "Reading the game image",
        &[("zh", "读取游戏镜像"), ("pt", "Lendo a imagem do jogo"), ("es", "Leyendo la imagen del juego"),
          ("pl", "Odczyt obrazu gry"), ("ru", "Чтение образа игры"), ("cs", "Čtení obrazu hry")],
    ),
    (
        "Linking the C runtime",
        &[("zh", "链接 C 运行库"), ("pt", "Ligando o runtime C"), ("es", "Enlazando el runtime de C"),
          ("pl", "Konsolidacja środowiska C"), ("ru", "Компоновка среды C"), ("cs", "Propojení runtime C")],
    ),
    (
        "Linking game modules",
        &[("zh", "链接游戏模块"), ("pt", "Ligando os módulos do jogo"), ("es", "Enlazando los módulos del juego"),
          ("pl", "Konsolidacja modułów gry"), ("ru", "Компоновка модулей игры"), ("cs", "Propojení modulů hry")],
    ),
    (
        "Protecting function starts",
        &[("zh", "保护函数入口"), ("pt", "Protegendo inícios de funções"), ("es", "Protegiendo inicios de funciones"),
          ("pl", "Ochrona początków funkcji"), ("ru", "Защита начал функций"), ("cs", "Ochrana začátků funkcí")],
    ),
    (
        "Preparing CPU compatibility",
        &[("zh", "准备 CPU 兼容性"), ("pt", "Preparando a compatibilidade da CPU"), ("es", "Preparando la compatibilidad de la CPU"),
          ("pl", "Przygotowywanie zgodności CPU"), ("ru", "Подготовка совместимости CPU"), ("cs", "Příprava kompatibility CPU")],
    ),
    (
        "Reading the content profile",
        &[("zh", "读取内容配置"), ("pt", "Lendo o perfil de conteúdo"), ("es", "Leyendo el perfil de contenido"),
          ("pl", "Odczyt profilu zawartości"), ("ru", "Чтение профиля содержимого"), ("cs", "Čtení profilu obsahu")],
    ),
    (
        "Applying patches",
        &[("zh", "应用补丁"), ("pt", "Aplicando patches"), ("es", "Aplicando parches"),
          ("pl", "Stosowanie patchy"), ("ru", "Применение патчей"), ("cs", "Použití záplat")],
    ),
    (
        "Starting the game",
        &[("zh", "启动游戏"), ("pt", "Iniciando o jogo"), ("es", "Iniciando el juego"),
          ("pl", "Uruchamianie gry"), ("ru", "Запуск игры"), ("cs", "Spouštění hry")],
    ),

    (
        "Now: the game's MSAA and FXAA smooth edges.",
        &[("zh", "当前：由游戏的 MSAA 和 FXAA 平滑边缘。"),
            ("pt", "Agora: o MSAA do jogo e o FXAA suavizam as bordas."),
            ("es", "Ahora: el MSAA del juego y FXAA suavizan los bordes."),
            ("pl", "Teraz: krawędzie wygładzają MSAA gry i FXAA."),
            ("ru", "Сейчас: края сглаживают MSAA игры и FXAA."),
        ],
    ),
    (
        "Now: FXAA smooths edges.",
        &[("zh", "当前：由 FXAA 平滑边缘。"),
            ("pt", "Agora: o FXAA suaviza as bordas."),
            ("es", "Ahora: FXAA suaviza los bordes."),
            ("pl", "Teraz: krawędzie wygładza FXAA."),
            ("ru", "Сейчас: края сглаживает FXAA."),
        ],
    ),
    (
        "Cheap smoothing of the 3D picture (the HUD stays sharp), a little soft. Not used while FSR 3 is on.",
        &[("zh", "开销很小的 3D 画面平滑（HUD 保持清晰），略显柔和。开启 FSR 3 时不使用。"),
            ("pt", "Suavização barata da imagem 3D (o HUD continua nítido), um pouco suave. Não é usada com o FSR 3 ligado."),
            ("es", "Suavizado barato de la imagen 3D (el HUD sigue nítido), algo suave. No se usa con FSR 3 activado."),
            ("pl", "Tanie wygładzanie obrazu 3D (HUD pozostaje ostry), nieco miękkie. Nieużywane, gdy włączony jest FSR 3."),
            ("ru", "Дешёвое сглаживание 3D-картинки (HUD остаётся чётким), немного мягкое. Не используется при включённом FSR 3."),
        ],
    ),
    // Graphics > Frame rate (2026-11-13): the game's own frame limiter.
    (
        "The game's own frame limiter. 120 and Unlimited go past 60 when your PC keeps up; the game's speed stays the same.",
        &[("zh", "游戏自带的帧率限制。电脑性能足够时，120 和无限制可以超过 60 帧；游戏速度保持不变。"),
            ("pt", "O limitador de quadros do próprio jogo. 120 e Ilimitado passam de 60 quando o PC aguenta; a velocidade do jogo continua a mesma."),
            ("es", "El limitador de fotogramas del propio juego. 120 e Ilimitado superan los 60 si tu PC puede; la velocidad del juego no cambia."),
            ("pl", "Własny ogranicznik klatek gry. 120 i Bez limitu przekraczają 60, gdy komputer daje radę; tempo gry się nie zmienia."),
            ("ru", "Собственный ограничитель кадров игры. 120 и «Без ограничений» дают больше 60, если ПК справляется; скорость игры не меняется."),
        ],
    ),
    (
        "60 FPS (the game's own)",
        &[("zh", "60 FPS（游戏默认）"), ("pt", "60 FPS (padrão do jogo)"), ("es", "60 FPS (el del juego)"), ("pl", "60 FPS (domyślne gry)"), ("ru", "60 FPS (как в игре)")],
    ),
    // The Graphics page (2026-11-13): display, resolution, anti-aliasing, upscaling, troubleshooting.
    ("Display", &[("pl", "Ekran"), ("ru", "Экран")]),
    (
        "Game MSAA (2x)",
        &[("zh", "游戏 MSAA（2x）"), ("pt", "MSAA do jogo (2x)"), ("es", "MSAA del juego (2x)"), ("pl", "MSAA gry (2x)"), ("ru", "MSAA игры (2x)")],
    ),
    (
        "On (experimental on AMD and Intel)",
        &[("zh", "开（AMD 和 Intel 上为实验性）"), 
            ("pt", "Ligado (experimental em AMD e Intel)"),
            ("es", "Activado (experimental en AMD e Intel)"),
            ("pl", "Wł. (eksperymentalnie na AMD i Intel)"),
            ("ru", "Вкл. (экспериментально на AMD и Intel)"),
        ],
    ),
    (
        "The game's own edge smoothing. Automatic turns it off on AMD and Intel cards on Windows, where it can draw black lines; On is experimental there.",
        &[("zh", "游戏自带的边缘平滑。在 Windows 上的 AMD 和 Intel 显卡上，“自动”会将其关闭，因为可能出现黑线；在这些显卡上“开”为实验性。"), 
            ("pt", "A suavização de bordas do próprio jogo. Automático a desliga em placas AMD e Intel no Windows, onde ela pode desenhar linhas pretas; Ligado é experimental nelas."),
            ("es", "El suavizado de bordes del propio juego. Automático lo desactiva en tarjetas AMD e Intel en Windows, donde puede dibujar líneas negras; Activado es experimental en ellas."),
            ("pl", "Własne wygładzanie krawędzi gry. Automatycznie wyłącza je na kartach AMD i Intel w Windows, gdzie może rysować czarne linie; Wł. jest tam eksperymentalne."),
            ("ru", "Собственное сглаживание краёв игры. «Автоматически» отключает его на видеокартах AMD и Intel в Windows, где оно может рисовать чёрные линии; «Вкл.» там экспериментально."),
        ],
    ),
    (
        "Temporal anti-aliasing (FSR 3)",
        &[("zh", "时间性抗锯齿（FSR 3）"), 
            ("pt", "Suavização temporal (FSR 3)"), ("es", "Suavizado temporal (FSR 3)"),
            ("pl", "Wygładzanie czasowe (FSR 3)"), ("ru", "Временное сглаживание (FSR 3)"),
        ],
    ),
    (
        "Smooths edges using the previous frames: the best quality. Costs about 3-6 ms on integrated graphics.",
        &[("zh", "利用之前的帧平滑边缘：画质最佳。在集成显卡上约耗时 3-6 毫秒。"), 
            ("pt", "Suaviza as bordas usando os quadros anteriores: a melhor qualidade. Custa cerca de 3-6 ms em placas integradas."),
            ("es", "Suaviza los bordes usando los fotogramas anteriores: la mejor calidad. Cuesta unos 3-6 ms en gráficos integrados."),
            ("pl", "Wygładza krawędzie na podstawie poprzednich klatek: najlepsza jakość. Kosztuje ok. 3-6 ms na grafice zintegrowanej."),
            ("ru", "Сглаживает края по предыдущим кадрам: лучшее качество. Стоит около 3–6 мс на встроенной графике."),
        ],
    ),
    (
        "Now: FSR 3 smooths edges (in a window the window is the render size).",
        &[("zh", "当前：FSR 3 平滑边缘（窗口模式下窗口即渲染尺寸）。"), 
            ("pt", "Agora: o FSR 3 suaviza as bordas (em janela, a janela tem o tamanho da renderização)."),
            ("es", "Ahora: FSR 3 suaviza los bordes (en ventana, la ventana tiene el tamaño del render)."),
            ("pl", "Teraz: FSR 3 wygładza krawędzie (w trybie okna okno ma rozmiar renderowania)."),
            ("ru", "Сейчас: FSR 3 сглаживает края (в оконном режиме окно имеет размер рендеринга)."),
        ],
    ),
    (
        "Now: FSR 3 smooths edges and enlarges the picture when the Render resolution is below your screen.",
        &[("zh", "当前：FSR 3 平滑边缘，并在渲染分辨率低于屏幕时放大画面。"), 
            ("pt", "Agora: o FSR 3 suaviza as bordas e amplia a imagem quando a resolução de renderização é menor que a tela."),
            ("es", "Ahora: FSR 3 suaviza los bordes y amplía la imagen cuando la resolución de render es menor que la pantalla."),
            ("pl", "Teraz: FSR 3 wygładza krawędzie i powiększa obraz, gdy rozdzielczość renderowania jest mniejsza niż ekran."),
            ("ru", "Сейчас: FSR 3 сглаживает края и увеличивает картинку, если разрешение рендеринга меньше экрана."),
        ],
    ),
    (
        "Now: only the game's MSAA smooths edges.",
        &[("zh", "当前：仅由游戏的 MSAA 平滑边缘。"), 
            ("pt", "Agora: só o MSAA do jogo suaviza as bordas."),
            ("es", "Ahora: solo el MSAA del juego suaviza los bordes."),
            ("pl", "Teraz: krawędzie wygładza tylko MSAA gry."),
            ("ru", "Сейчас: края сглаживает только MSAA игры."),
        ],
    ),
    (
        "Now: no edge smoothing. Turn FSR 3 or FXAA on to smooth jagged edges.",
        &[("zh", "当前：没有边缘平滑。开启 FSR 3 或 FXAA 以平滑锯齿。"), 
            ("pt", "Agora: sem suavização de bordas. Ligue o FSR 3 ou o FXAA para suavizar o serrilhado."),
            ("es", "Ahora: sin suavizado de bordes. Activa FSR 3 o FXAA para suavizar los dientes de sierra."),
            ("pl", "Teraz: bez wygładzania krawędzi. Włącz FSR 3 lub FXAA, aby wygładzić poszarpane krawędzie."),
            ("ru", "Сейчас: без сглаживания. Включите FSR 3 или FXAA, чтобы сгладить зубчатые края."),
        ],
    ),
    (
        "Used when the Render resolution is below the window or screen: AMD FSR 1 enlarges it sharper than a plain stretch.",
        &[("zh", "当渲染分辨率低于窗口或屏幕时使用：AMD FSR 1 的放大比普通拉伸更清晰。"), 
            ("pt", "Usado quando a resolução de renderização é menor que a janela ou a tela: o AMD FSR 1 amplia com mais nitidez que esticar simples."),
            ("es", "Se usa cuando la resolución de render es menor que la ventana o la pantalla: AMD FSR 1 la amplía con más nitidez que un estiramiento simple."),
            ("pl", "Używane, gdy rozdzielczość renderowania jest mniejsza niż okno lub ekran: AMD FSR 1 powiększa ostrzej niż zwykłe rozciągnięcie."),
            ("ru", "Используется, когда разрешение рендеринга меньше окна или экрана: AMD FSR 1 увеличивает картинку чётче простого растяжения."),
        ],
    ),
    (
        "Plain stretch",
        &[("zh", "普通拉伸"), ("pt", "Esticar simples"), ("es", "Estiramiento simple"), ("pl", "Zwykłe rozciągnięcie"), ("ru", "Простое растяжение")],
    ),
    (
        "FSR 3 (set in Anti-aliasing)",
        &[("zh", "FSR 3（在“抗锯齿”中设置）"), 
            ("pt", "FSR 3 (definido em Suavização de bordas)"),
            ("es", "FSR 3 (definido en Suavizado de bordes)"),
            ("pl", "FSR 3 (ustawione w Wygładzanie krawędzi)"),
            ("ru", "FSR 3 (задано в разделе «Сглаживание»)"),
        ],
    ),
    (
        "Adds back detail after smoothing or enlarging. Also in the in-game menu.",
        &[("zh", "在平滑或放大后找回细节。游戏内菜单中也有此项。"), 
            ("pt", "Devolve detalhes depois de suavizar ou ampliar. Também no menu do jogo."),
            ("es", "Recupera detalle tras suavizar o ampliar. También en el menú del juego."),
            ("pl", "Przywraca szczegóły po wygładzeniu lub powiększeniu. Także w menu gry."),
            ("ru", "Возвращает детали после сглаживания или увеличения. Также в игровом меню."),
        ],
    ),
    (
        "Turn Sharpening on to use this.",
        &[("zh", "开启锐化后才能使用。"), 
            ("pt", "Ligue a nitidez para usar isto."),
            ("es", "Activa la nitidez para usar esto."),
            ("pl", "Włącz wyostrzanie, aby tego użyć."),
            ("ru", "Включите повышение резкости, чтобы использовать это."),
        ],
    ),
    (
        "Native is the sharpest; lower gives more FPS and is enlarged to the window.",
        &[("zh", "原生最清晰；更低的分辨率帧率更高，并会放大到窗口。"), 
            ("pt", "Nativa é a mais nítida; menor dá mais FPS e é ampliada até a janela."),
            ("es", "Nativa es la más nítida; menor da más FPS y se amplía a la ventana."),
            ("pl", "Natywna jest najostrzejsza; niższa daje więcej FPS i jest powiększana do okna."),
            ("ru", "Родное — самое чёткое; ниже — больше FPS, картинка растягивается до окна."),
        ],
    ),
    (
        "Off (game default)",
        &[("zh", "关（游戏默认）"), 
            ("pt", "Desligado (padrão do jogo)"), ("es", "Desactivado (predeterminado del juego)"),
            ("pl", "Wył. (domyślne gry)"), ("ru", "Выкл. (по умолчанию в игре)"),
        ],
    ),
    (
        "Rows marked restart apply when the game starts; the in-game menu (F1 or Select+Start) changes the others while you play.",
        &[("zh", "标有“重启”的项在游戏启动时生效；其他项可在游戏中通过游戏内菜单（F1 或 SEL+STR）更改。"), 
            ("pt", "As linhas marcadas com reiniciar valem ao abrir o jogo; o menu do jogo (F1 ou SEL+STR) muda as outras enquanto você joga."),
            ("es", "Las filas marcadas con reiniciar se aplican al iniciar el juego; el menú del juego (F1 o SEL+STR) cambia las demás mientras juegas."),
            ("pl", "Wiersze oznaczone jako restart działają po uruchomieniu gry; menu gry (F1 lub SEL+STR) zmienia pozostałe w trakcie gry."),
            ("ru", "Строки с пометкой «перезапуск» применяются при запуске игры; игровое меню (F1 или SEL+STR) меняет остальные во время игры."),
        ],
    ),
    (
        "Screenshot key: F12",
        &[("zh", "截图键：F12"), 
            ("pt", "Tecla de captura: F12"), ("es", "Tecla de captura: F12"),
            ("pl", "Klawisz zrzutu ekranu: F12"), ("ru", "Клавиша скриншота: F12"),
        ],
    ),
    (
        "Troubleshooting",
        &[("zh", "故障排除"), 
            ("pt", "Solução de problemas"), ("es", "Solución de problemas"),
            ("pl", "Rozwiązywanie problemów"), ("ru", "Устранение неполадок"),
        ],
    ),
    (
        "Have PKG files instead? Install them here.",
        &[("zh", "只有 PKG 文件？在这里安装。"), 
            ("pt", "Tem arquivos PKG? Instale-os aqui."), ("es", "¿Tienes archivos PKG? Instálalos aquí."),
            ("pl", "Masz pliki PKG? Zainstaluj je tutaj."), ("ru", "Есть файлы PKG? Установите их здесь."),
        ],
    ),
    ("Automatic ({}: off)", &[("pl", "Automatycznie ({}: wył.)"), ("ru", "Автоматически ({}: выкл.)")]),
    ("Automatic ({}: on)", &[("pl", "Automatycznie ({}: wł.)"), ("ru", "Автоматически ({}: вкл.)")]),
    // Graphics > Effects: spatial anti-aliasing (FXAA / SMAA) and a pointer to the port's TAA.
    (
        "Anti-aliasing",
        &[
            ("zh", "抗锯齿"),
            ("pt", "Suavização de bordas"), ("es", "Suavizado de bordes"),
            ("pl", "Wygładzanie krawędzi"), ("ru", "Сглаживание"),
            ("cs", "Vyhlazování hran"),
        ],
    ),
    // The switch attacks of the Controls page, in the Python's Portuguese and Spanish.
    (
        "Switch attacks on L1 + d-pad and L1 + Cross",
        &[
            ("zh", "使用 L1 + 方向键及 L1 + 叉键发动切换攻击"),
            ("pt", "Ataques de troca com L1 + direcional e L1 + X"),
            ("es", "Ataques de cambio con L1 + cruceta y L1 + X"),
            ("cs", "Útoky při výměně zbraně na L1 + D-pad a L1 + Křížek"),
        ],
    ),
    (
        "(alternative)",
        &[
            ("zh", "（备用）"),
            ("pt", "(alternativa)"),
            ("es", "(alternativa)"),
        ],
    ),
    (
        "(2nd alternative)",
        &[
            ("zh", "（备用 2）"),
            ("pt", "(2ª alternativa)"),
            ("es", "(2.ª alternativa)"),
        ],
    ),
    (
        "Keys on the icons",
        &[
            ("zh", "图标显示的按键"),
            ("pt", "Teclas nos ícones"),
            ("es", "Teclas en los iconos"),
        ],
    ),
    (
        "Main key (default)",
        &[
            ("zh", "主按键（默认）"),
            ("pt", "Tecla principal (padrão)"),
            ("es", "Tecla principal (por defecto)"),
        ],
    ),
    (
        "Alternative key",
        &[
            ("zh", "备用按键"),
            ("pt", "Tecla alternativa"),
            ("es", "Tecla alternativa"),
        ],
    ),
    (
        "Which input the keyboard icons in the game show for a button that has an alternative: its main key, its alternative key on every icon, or its alternative key only on the Muses' lyre while the other icons keep the main key. A button without an alternative always shows its main input. Applied when the game starts.",
        &[
            ("zh", "当按键设置了备用输入时，游戏内键盘图标显示哪一个输入：主按键、所有图标上的备用按键，或仅在缪斯竖琴上显示备用按键（其他图标仍显示主按键）。没有备用输入的按键始终显示主输入。下次启动游戏生效。"),
            ("pt", "Qual entrada os ícones de teclado no jogo mostram para um botão que tem alternativa: a tecla principal, a alternativa em todos os ícones, ou a alternativa só na lira das Musas, com os outros ícones na principal. Um botão sem alternativa sempre mostra a entrada principal. Aplicado ao iniciar o jogo."),
            ("es", "Qué entrada muestran los iconos de teclado en el juego para un botón que tiene alternativa: la tecla principal, la alternativa en todos los iconos, o la alternativa solo en la lira de las Musas, con los demás iconos en la principal. Un botón sin alternativa siempre muestra su entrada principal. Se aplica al iniciar el juego."),
        ],
    ),
    (
        "Alternative key on the lyre only",
        &[
            ("zh", "仅在竖琴上显示备用按键"),
            ("pt", "Tecla alternativa só na lira"),
            ("es", "Tecla alternativa solo en la lira"),
        ],
    ),
    (
        "Key colors",
        &[
            ("zh", "按键颜色"),
            ("pt", "Cores das teclas"),
            ("es", "Colores de las teclas"),
        ],
    ),
    (
        "Gray (default)",
        &[
            ("zh", "灰色（默认）"),
            ("pt", "Cinza (padrão)"),
            ("es", "Gris (por defecto)"),
        ],
    ),
    (
        "PlayStation colors",
        &[
            ("zh", "PlayStation 配色"),
            ("pt", "Cores do PlayStation"),
            ("es", "Colores de PlayStation"),
        ],
    ),
    (
        "Custom",
        &[
            ("zh", "自定义"),
            ("pt", "Personalizadas"),
            ("es", "Personalizados"),
        ],
    ),
    (
        "Face button colors",
        &[
            ("zh", "面键颜色"),
            ("pt", "Cores dos botões"),
            ("es", "Colores de los botones"),
        ],
    ),
    (
        "Gray",
        &[
            ("zh", "灰色"),
            ("pt", "Cinza"),
            ("es", "Gris"),
        ],
    ),
    (
        "White",
        &[
            ("zh", "白色"),
            ("pt", "Branco"),
            ("es", "Blanco"),
        ],
    ),
    (
        "Blue",
        &[
            ("zh", "蓝色"),
            ("pt", "Azul"),
            ("es", "Azul"),
        ],
    ),
    (
        "Orange",
        &[
            ("zh", "橙色"),
            ("pt", "Laranja"),
            ("es", "Naranja"),
        ],
    ),
    (
        "Green",
        &[
            ("zh", "绿色"),
            ("pt", "Verde"),
            ("es", "Verde"),
        ],
    ),
    (
        "Red",
        &[
            ("zh", "红色"),
            ("pt", "Vermelho"),
            ("es", "Rojo"),
        ],
    ),
    (
        "Pink",
        &[
            ("zh", "粉色"),
            ("pt", "Rosa"),
            ("es", "Rosa"),
        ],
    ),
    (
        "Yellow",
        &[
            ("zh", "黄色"),
            ("pt", "Amarelo"),
            ("es", "Amarillo"),
        ],
    ),
    (
        "Purple",
        &[
            ("zh", "紫色"),
            ("pt", "Roxo"),
            ("es", "Morado"),
        ],
    ),
    (
        "Colour of the key labels of Cross, Circle, Square and Triangle on the keyboard icons, the Muses' lyre included; every other icon keeps its colour. PlayStation colors are the symbols' own colours; Custom picks one for each button. Applied when the game starts.",
        &[
            ("zh", "键盘图标上叉号、圆圈、方块和三角按键标签的颜色，缪斯竖琴上的也一样；其他图标保持原色。“PlayStation 配色”使用各符号自身的颜色；“自定义”可为每个按键单独选色。下次启动游戏生效。"),
            ("pt", "Cor das teclas de X, Círculo, Quadrado e Triângulo nos ícones de teclado, inclusive na lira das Musas; os outros ícones ficam como estão. \"Cores do PlayStation\" usa as cores dos próprios símbolos; \"Personalizadas\" escolhe uma cor para cada botão. Aplicado ao iniciar o jogo."),
            ("es", "Color de las teclas de X, Círculo, Cuadrado y Triángulo en los iconos de teclado, incluida la lira de las Musas; los demás iconos conservan su color. \"Colores de PlayStation\" usa los colores de los propios símbolos; \"Personalizados\" elige un color para cada botón. Se aplica al iniciar el juego."),
        ],
    ),
    (
        "Graphics card not checked: the game picks one.",
        &[
            ("zh", "尚未检测显卡：由游戏自动选择。"),("pt", "Placa de vídeo não verificada: o jogo escolhe uma."),
            ("cs", "Grafická karta není zkontrolována: hra si nějakou vybere."),
        ],
    ),
    (
        "The port folder is incomplete. Missing from {}:\n\n{}\n\nDownload the package again from the releases page and extract all of it; the launcher must stay inside that folder.",
        &[
            ("zh", "移植版文件夹不完整。{} 中缺少：\n\n{}\n\n请从发布页面重新下载安装包并完整解压；启动器必须保留在该文件夹内。"),("pt", "A pasta do port está incompleta. Faltando em {}:\n\n{}\n\nBaixe o pacote de novo na página de releases e extraia tudo; o launcher precisa ficar dentro dessa pasta."),
            ("cs", "Složka portu je neúplná. Chybí v {}:\n\n{}\n\nStáhněte balíček znovu ze stránky vydání a rozbalte ho celý; launcher musí zůstat uvnitř té složky."),
        ],
    ),
    (
        "From a source checkout, build.sh builds them.",
        &[
            ("zh", "使用源码时，可运行 build.sh 构建这些文件。"),("pt", "Num checkout do código-fonte, o build.sh gera esses arquivos."),
            ("cs", "Ze zdrojového checkoutu je vytvoří build.sh."),
        ],
    ),
    (
        "Missing or empty files:",
        &[
            ("zh", "缺失或为空的文件："),("pt", "Arquivos ausentes ou vazios:"),
            ("cs", "Chybějící nebo prázdné soubory:"),
        ],
    ),
    (
        "Initial setup",
        &[
            ("zh", "初始设置"),("pt", "Configuração inicial"),
            ("cs", "První nastavení"),
        ],
    ),
    // The setup's step line, whole: the table's "Step {} of {}" ("Etapa") is the old controller
    // wizard's. "Skip" and "Back" come from the table.
    (
        "Step {} of {} · {}",
        &[
            ("zh", "第 {} 步，共 {} 步 · {}"),("pt", "Passo {} de {} · {}"),
            ("cs", "Krok {} z {} · {}"),
        ],
    ),
    (
        "Video",
        &[
            ("zh", "视频"),("pt", "Vídeo"),("es", "Vídeo"),("pl", "Obraz"),("ru", "Видео"),
            ("cs", "Video"),
        ],
    ),
    (
        "Next",
        &[
            ("zh", "下一步"),("pt", "Avançar"),
            ("cs", "Další"),
        ],
    ),
    (
        "Finish",
        &[
            ("zh", "完成"),("pt", "Concluir"),
            ("cs", "Dokončit"),
        ],
    ),
    (
        "Choose the folder of your game dump. The update folder is optional.",
        &[
            ("zh", "选择游戏转储文件夹。更新文件夹可不选。"),("pt", "Escolha a pasta do dump do jogo. A pasta da atualização é opcional."),
            ("cs", "Vyberte složku s dumpem hry. Složka aktualizace je volitelná."),
        ],
    ),
    (
        "The game runs on this graphics card.",
        &[
            ("zh", "游戏使用此显卡运行。"),("pt", "O jogo roda nesta placa de vídeo."),
            ("cs", "Hra běží na této grafické kartě."),
        ],
    ),
    (
        "Resolution and frame rate. The in-game menu (F1 or Select+Start) changes the same values.",
        &[
            ("zh", "分辨率与帧率。游戏内菜单（F1 或 SEL+STR）也可修改这些设置。"),("pt", "Resolução e taxa de quadros. O menu do jogo (F1 ou SEL+STR) muda os mesmos valores."),
            ("cs", "Rozlišení a snímková frekvence. Herní menu (F1 nebo SEL+STR) mění stejné hodnoty."),
        ],
    ),
    (
        "You can change all of this later in the Graphics, Performance and Game tabs.",
        &[
            ("zh", "之后可在“画面”“性能”和“游戏”页面修改这些设置。"),("pt", "Tudo isso pode ser mudado depois nas abas Graphics, Performance e Game."),
            ("cs", "To vše můžete později změnit na kartách Grafika, Výkon a Hra."),
        ],
    ),
    (
        "{} lines kept",
        &[
            ("zh", "保留 {} 行"),
            ("pt", "{} linhas mantidas"),
            ("es", "{} líneas guardadas"),
            ("ru", "{} строк хранится"),
            ("cs", "Uchováno řádků: {}"),
        ],
    ),
    (
        "Open last_run.log",
        &[
            ("zh", "打开 last_run.log"),
            ("pt", "Abrir last_run.log"),
            ("es", "Abrir last_run.log"),
            ("ru", "Открыть last_run.log"),
            ("cs", "Otevřít last_run.log"),
        ],
    ),
    (
        "Americas",
        &[
            ("zh", "美洲"),("pt", "Américas"), ("es", "América"), ("ru", "Америка"),
            ("cs", "Amerika"),
        ],
    ),
    (
        "Europe",
        &[
            ("zh", "欧洲"),("pt", "Europa"), ("es", "Europa"), ("ru", "Европа"),
            ("cs", "Evropa"),
        ],
    ),
    (
        "Asia & Middle East",
        &[
            ("zh", "亚洲及中东"),
            ("pt", "Ásia e Oriente Médio"),
            ("es", "Asia y Oriente Medio"),
            ("ru", "Азия и Ближний Восток"),
            ("cs", "Asie a Blízký východ"),
        ],
    ),
    (
        "These files could not be read:\n\n{}\n\nThe launcher shows default values for what it could not read. The files stay as they are until you save (Save or PLAY), which writes what it shows.",
        &[
            ("zh", "无法读取以下文件：\n\n{}\n\n启动器会为无法读取的设置显示默认值。在点击“保存”或“开始游戏”前，文件保持原样；保存时会写入当前显示的设置。"),(
            "pt",
            "Não foi possível ler estes arquivos:\n\n{}\n\nO launcher mostra valores padrão no lugar do que não conseguiu ler. Os arquivos ficam como estão até você salvar (Salvar ou JOGAR), o que grava o que ele mostra.",
        ),
            ("cs", "Tyto soubory se nepodařilo přečíst:\n\n{}\n\nLauncher zobrazuje výchozí hodnoty pro to, co nepřečetl. Soubory zůstanou beze změny, dokud neuložíte (Uložit nebo HRÁT), čímž se zapíše to, co launcher ukazuje."),
        ],
    ),
    (
        "mods_presets.json could not be read, so no preset is listed and the file is left as it is. Fix or delete it to save presets again.",
        &[
            ("zh", "无法读取 mods_presets.json，因此不显示预设，文件保持原样。修复或删除该文件后，才可再次保存预设。"),(
            "pt",
            "Não foi possível ler mods_presets.json; nenhum preset é listado e o arquivo fica como está. Corrija ou apague o arquivo para voltar a salvar presets.",
        ),
            ("cs", "Soubor mods_presets.json se nepodařilo přečíst, proto se nezobrazuje žádná předvolba a soubor zůstává beze změny. Opravte ho nebo smažte, abyste mohli předvolby znovu ukládat."),
        ],
    ),
    // The drawer subtitles (ruling R56: the mockup's English and Portuguese). The Graphics and
    // Game ones are keys of the JSON table, and the Trophies and Mods ones are among its extra
    // texts in Portuguese, which `tr` reads first (the Trophies one in the 2.6.0 wording).
    (
        "Frame rate, shaders and GPU data paths. Applied when the game starts.",
        &[
            ("zh", "帧率、着色器与 GPU 数据传输方式。启动游戏时生效。"),(
            "pt",
            "Taxa de quadros, shaders e caminhos de dados da GPU. Aplicado ao iniciar o jogo.",
        ),
            ("cs", "Cesty ke snímkové frekvenci, shaderům a datům GPU. Použije se při spuštění hry."),
        ],
    ),
    (
        "Keyboard, mouse and gamepad mapping.",
        &[
            ("zh", "键盘、鼠标与手柄映射。"),("pt", "Mapeamento de teclado, mouse e controle."),
            ("cs", "Mapování klávesnice, myši a gamepadu."),
        ],
    ),
    (
        "Launcher options, diagnostics and system tools.",
        &[
            ("zh", "启动器选项、诊断与系统工具。"),(
            "pt",
            "Opções do launcher, diagnóstico e ferramentas do sistema.",
        ),
            ("cs", "Možnosti launcheru, diagnostika a systémové nástroje."),
        ],
    ),
    (
        "Output of the last start. last_run.log holds the same text.",
        &[
            ("zh", "上次启动的输出。相同内容也保存在 last_run.log。"),(
            "pt",
            "Saída da última execução. last_run.log tem o mesmo texto.",
        ),
            ("cs", "Výstup posledního spuštění. last_run.log obsahuje stejný text."),
        ],
    ),
    // The word of the native render resolution's label, when the tables have no whole label.
    ("Native", &[
            ("zh", "原生"),("pt", "Nativa")]),
    // GUI Scale's default choice (Advanced → Launcher).
    (
        "Auto (fits the screen)",
        &[
            ("zh", "自动（适应屏幕）"),
            ("pt", "Automático (cabe na tela)"),
            ("es", "Automático (se ajusta a la pantalla)"),
            ("cs", "Auto (přizpůsobí se obrazovce)"),
        ],
    ),
    // The Home saves chip (the Python's "• No saves yet: the game creates them in {}" and
    // "✓ Saves found in {}" without the folder) and the splash hint.
    ("• No saves yet", &[
            ("zh", "• 暂无存档"),("pt", "• Nenhum save ainda")]),
    (
        "✓ Saves found",
        &[
            ("zh", "✓ 已找到存档"),("pt", "✓ Saves encontrados"), ("es", "✓ Partidas guardadas"),
            ("cs", "✓ Uložené hry nalezeny"),
        ],
    ),
    // The Home hint line after a start that left patches out (ruling R85): the Python's
    // "{} not found in this eboot.bin at the last start (see Log)" with the word it followed.
    (
        "{} patches not found in this eboot.bin at the last start (see Log)",
        &[
            ("zh", "上次启动时，有 {} 项补丁未在此 eboot.bin 中找到匹配位置（见“日志”）"),(
            "pt",
            "{} patches não encontrados neste eboot.bin na última inicialização (veja o Registro)",
        ),
            ("cs", "Záplat nenalezeno při posledním startu v tomto eboot.bin: {} (viz Záznam)"),
        ],
    ),
    // The Home graphics card chip when the probe did not answer.
    (
        "• GPU: not checked",
        &[
            ("zh", "• GPU：尚未检测"),("pt", "• GPU: não verificada"), ("es", "• GPU: sin comprobar"),
            ("cs", "• GPU: nezkontrolováno"),
        ],
    ),
    ("any key skips", &[
            ("zh", "按任意键跳过"),("pt", "qualquer tecla pula")]),
    // The splash's two checks (ruling R97).
    (
        "Checking the settings…",
        &[
            ("zh", "正在检查设置…"),("pt", "Verificando as configurações…"),
            ("cs", "Kontroluji nastavení…"),
        ],
    ),
    (
        "Checking for updates…",
        &[
            ("zh", "正在检查更新…"),("pt", "Verificando atualizações…"),
            ("cs", "Kontroluji aktualizace…"),
        ],
    ),
    (
        "Effects",
        &[("pt", "Efeitos"), ("es", "Efectos"), ("ru", "Эффекты")],
    ),
    (
        "Embers and flames on the Home screen. Off saves GPU time.",
        &[
            ("zh", "在主页显示余烬和火焰效果。关闭可减少 GPU 开销。"),
            (
                "pt",
                "Brasas e chamas na tela inicial. Desligado economiza GPU.",
            ),
            (
                "es",
                "Brasas y llamas en la pantalla inicial. Apagado ahorra GPU.",
            ),
            (
                "ru",
                "Угли и пламя на главном экране. Выключено — экономия GPU.",
            ),
            ("cs", "Žhavé uhlíky a plameny na domovské obrazovce. Vypnuto šetří čas GPU."),
        ],
    ),
    (
        "Release",
        &[
            ("ar", "الإصدار"),
            ("es", "Lanzamiento"),
            ("pt", "Lançamento"),
            ("fr", "Version"),
            ("de", "Veröffentlichung"),
            ("it", "Versione"),
            ("pl", "Wydanie"),
            ("tr", "Sürüm"),
            ("zh", "正式版"),
            ("ja", "リリース"),
            ("ko", "릴리스"),
            ("id", "Rilis"),
            ("ru", "Релиз"),
            ("cs", "Vydání"),
        ],
    ),
    (
        "Pre-release",
        &[
            ("ar", "إصدار تجريبي"),
            ("es", "Prelanzamiento"),
            ("pt", "Pré-lançamento"),
            ("fr", "Préversion"),
            ("de", "Vorabversion"),
            ("it", "Versione preliminare"),
            ("pl", "Wersja przedpremierowa"),
            ("tr", "Ön sürüm"),
            ("zh", "预发布版"),
            ("ja", "プレリリース"),
            ("ko", "사전 릴리스"),
            ("id", "Pra-rilis"),
            ("ru", "Предрелиз"),
            ("cs", "Předběžné vydání"),
        ],
    ),
    (
        "Releases",
        &[
            ("ar", "الإصدارات"),
            ("es", "Lanzamientos"),
            ("pt", "Lançamentos"),
            ("fr", "Versions"),
            ("de", "Veröffentlichungen"),
            ("it", "Versioni"),
            ("pl", "Wydania"),
            ("tr", "Sürümler"),
            ("zh", "正式版"),
            ("ja", "リリース"),
            ("ko", "릴리스"),
            ("id", "Rilis"),
            ("ru", "Релизы"),
            ("cs", "Vydání"),
        ],
    ),
    (
        "Pre-releases",
        &[
            ("ar", "إصدارات تجريبية"),
            ("es", "Prelanzamientos"),
            ("pt", "Pré-lançamentos"),
            ("fr", "Préversions"),
            ("de", "Vorabversionen"),
            ("it", "Versioni preliminari"),
            ("pl", "Wersje przedpremierowe"),
            ("tr", "Ön sürümler"),
            ("zh", "预发布版"),
            ("ja", "プレリリース"),
            ("ko", "사전 릴리스"),
            ("id", "Pra-rilis"),
            ("ru", "Предрелизы"),
            ("cs", "Předběžná vydání"),
        ],
    ),
    (
        "new",
        &[
            ("ar", "جديد"),
            ("es", "nuevo"),
            ("pt", "novo"),
            ("fr", "nouveau"),
            ("de", "neu"),
            ("it", "nuovo"),
            ("pl", "nowe"),
            ("tr", "yeni"),
            ("zh", "新"),
            ("ja", "新着"),
            ("ko", "신규"),
            ("id", "baru"),
            ("ru", "новое"),
            ("cs", "nové"),
        ],
    ),
    (
        "{} available",
        &[
            ("ar", "{} متاح"),
            ("es", "{} disponible"),
            ("pt", "{} disponível"),
            ("fr", "{} disponible"),
            ("de", "{} verfügbar"),
            ("it", "{} disponibile"),
            ("pl", "{} dostępne"),
            ("tr", "{} mevcut"),
            ("zh", "{} 可用"),
            ("ja", "{} が利用可能"),
            ("ko", "{} 사용 가능"),
            ("id", "{} tersedia"),
            ("ru", "{} доступно"),
            ("cs", "Dostupné: {}"),
        ],
    ),
    (
        "Fetching…",
        &[
            ("ar", "جارٍ الجلب…"),
            ("es", "Obteniendo…"),
            ("pt", "Buscando…"),
            ("fr", "Récupération…"),
            ("de", "Wird abgerufen…"),
            ("it", "Recupero…"),
            ("pl", "Pobieranie…"),
            ("tr", "Alınıyor…"),
            ("zh", "正在获取…"),
            ("ja", "取得中…"),
            ("ko", "가져오는 중…"),
            ("id", "Mengambil…"),
            ("ru", "Загрузка…"),
            ("cs", "Stahuji…"),
        ],
    ),
    (
        "Could not fetch the versions",
        &[
            ("ar", "تعذّر جلب الإصدارات"),
            ("es", "No se pudieron obtener las versiones"),
            ("pt", "Não foi possível buscar as versões"),
            ("fr", "Impossible de récupérer les versions"),
            ("de", "Die Versionen konnten nicht abgerufen werden"),
            ("it", "Impossibile recuperare le versioni"),
            ("pl", "Nie udało się pobrać wersji"),
            ("tr", "Sürümler alınamadı"),
            ("zh", "无法获取版本"),
            ("ja", "バージョンを取得できませんでした"),
            ("ko", "버전을 가져올 수 없습니다"),
            ("id", "Gagal mengambil versi"),
            ("ru", "Не удалось получить версии"),
            ("cs", "Nepodařilo se načíst verze"),
        ],
    ),
    (
        "No test builds",
        &[
            ("ar", "لا توجد إصدارات اختبارية"),
            ("es", "No hay compilaciones de prueba"),
            ("pt", "Sem builds de teste"),
            ("fr", "Aucune build de test"),
            ("de", "Keine Test-Builds"),
            ("it", "Nessuna build di test"),
            ("pl", "Brak wersji testowych"),
            ("tr", "Test sürümü yok"),
            ("zh", "没有测试版本"),
            ("ja", "テストビルドはありません"),
            ("ko", "테스트 빌드 없음"),
            ("id", "Tidak ada build uji"),
            ("ru", "Нет тестовых сборок"),
            ("cs", "Žádná testovací sestavení"),
        ],
    ),
    (
        "No test builds for Linux",
        &[
            ("ar", "لا توجد إصدارات اختبارية لنظام Linux"),
            ("es", "No hay compilaciones de prueba para Linux"),
            ("pt", "Sem builds de teste para Linux"),
            ("fr", "Aucune build de test pour Linux"),
            ("de", "Keine Test-Builds für Linux"),
            ("it", "Nessuna build di test per Linux"),
            ("pl", "Brak wersji testowych dla Linuksa"),
            ("tr", "Linux için test sürümü yok"),
            ("zh", "没有适用于 Linux 的测试版本"),
            ("ja", "Linux 向けのテストビルドはありません"),
            ("ko", "Linux용 테스트 빌드 없음"),
            ("id", "Tidak ada build uji untuk Linux"),
            ("ru", "Нет тестовых сборок для Linux"),
            ("cs", "Žádná testovací sestavení pro Linux"),
        ],
    ),
    (
        "This version is older than the installed one.",
        &[
            ("ar", "هذا الإصدار أقدم من الإصدار المثبّت."),
            ("es", "Esta versión es anterior a la instalada."),
            ("pt", "Esta versão é mais antiga que a instalada."),
            ("fr", "Cette version est plus ancienne que celle installée."),
            ("de", "Diese Version ist älter als die installierte."),
            ("it", "Questa versione è più vecchia di quella installata."),
            ("pl", "Ta wersja jest starsza od zainstalowanej."),
            ("tr", "Bu sürüm, yüklü olandan eskidir."),
            ("zh", "此版本比已安装的版本旧。"),
            ("ja", "このバージョンはインストール済みのものより古いです。"),
            ("ko", "이 버전은 설치된 버전보다 오래되었습니다."),
            ("id", "Versi ini lebih lama dari yang terpasang."),
            ("ru", "Эта версия старше установленной."),
            ("cs", "Tato verze je starší než nainstalovaná."),
        ],
    ),
    (
        "FSR 3.1 (native HUD and text)",
        &[
            ("zh", "FSR 3.1（原生 HUD 与文字）"),
            ("pt", "FSR 3.1 (HUD e texto nativos)"),
            ("es", "FSR 3.1 (HUD y texto nativos)"),
            ("cs", "FSR 3.1 (nativní HUD a text)"),
        ],
    ),
    (
        "FSR 3.1 (native HUD and text): the game keeps its own 1920x1080 targets, so the HUD, text and loading screens are not stretched (FSR 3.1 draws everything at 1918x1078 with Native AA). Has the port's own sharpening in the in-game menu. Experimental.",
        &[
            ("zh", "FSR 3.1（原生 HUD 与文字）：游戏保留自身的 1920x1080 渲染目标，因此 HUD、文字和加载画面不会被拉伸（原生 AA 下的 FSR 3.1 会以 1918x1078 绘制全部内容）。游戏内菜单提供本移植版自带的锐化。实验性功能。"),
            ("pt", "FSR 3.1 (HUD e texto nativos): o jogo mantém seus próprios alvos de 1920x1080, então a HUD, o texto e as telas de carregamento não são esticados (o FSR 3.1 desenha tudo em 1918x1078 com Native AA). Tem a nitidez própria do port no menu do jogo. Experimental."),
            ("es", "FSR 3.1 (HUD y texto nativos): el juego mantiene sus propios objetivos de 1920x1080, así que el HUD, el texto y las pantallas de carga no se estiran (el FSR 3.1 dibuja todo a 1918x1078 con Native AA). Tiene el enfoque propio del port en el menú del juego. Experimental."),
            ("cs", "FSR 3.1 (nativní HUD a text): hra si ponechá vlastní cíle 1920×1080, takže HUD, text a loadingy se neroztahují (FSR 3.1 s Native AA kreslí všechno v 1918×1078). V herním menu má vlastní ostření portu. Experimentální."),
        ],
    ),
    (
        "Free camera (experimental)",
        &[
            ("pt", "Câmera livre (experimental)"),
            ("es", "Cámara libre (experimental)"),
            ("zh", "自由镜头（实验性）"),
            ("id", "Kamera bebas (eksperimental)"),
        ],
    ),
    (
        "Free camera on/off",
        &[
            ("pt", "Câmera livre: liga/desliga"),
            ("es", "Cámara libre: activar/desactivar"),
            ("zh", "自由镜头：开/关"),
            ("id", "Kamera bebas: nyala/mati"),
        ],
    ),
    (
        "Tap R3",
        &[("pt", "Toque no R3"), ("es", "Toque de R3"), ("zh", "轻按 R3"), ("id", "Ketuk R3")],
    ),
    (
        "Turn off all cheats",
        &[("zh", "关闭所有作弊"), ("pt", "Desligar todos os cheats"), ("es", "Desactivar todos los trucos"), ("cs", "Vypnout všechny cheaty"), ("ru", "Отключить все читы"), ("fr", "Désactiver toutes les astuces"), ("de", "Alle Cheats ausschalten"), ("it", "Disattiva tutti i trucchi"), ("pl", "Wyłącz wszystkie kody"), ("tr", "Tüm hileleri kapat"), ("id", "Matikan semua cheat")],
    ),
    (
        "Trophy notifications",
        &[("zh", "奖杯通知"), ("pt", "Notificações de troféu"), ("es", "Notificaciones de trofeos"), ("cs", "Oznámení o trofejích"), ("ru", "Уведомления о трофеях"), ("fr", "Notifications de trophées"), ("de", "Trophäen-Benachrichtigungen"), ("it", "Notifiche dei trofei"), ("pl", "Powiadomienia o trofeach"), ("tr", "Kupa bildirimleri"), ("id", "Notifikasi trofi")],
    ),
    (
        "Mute the trophy sound",
        &[("zh", "静音奖杯提示音"), ("pt", "Silenciar o som do troféu"), ("es", "Silenciar el sonido de trofeo"), ("cs", "Ztlumit zvuk trofeje"), ("ru", "Отключить звук трофея"), ("fr", "Couper le son des trophées"), ("de", "Trophäenton stummschalten"), ("it", "Disattiva il suono dei trofei"), ("pl", "Wycisz dźwięk trofeum"), ("tr", "Kupa sesini kapat"), ("id", "Bisukan suara trofi")],
    ),
    (
        "Trophy sound volume",
        &[("zh", "奖杯提示音音量"), ("pt", "Volume do som do troféu"), ("es", "Volumen del sonido de trofeo"), ("cs", "Hlasitost zvuku trofeje"), ("ru", "Громкость звука трофея"), ("fr", "Volume du son des trophées"), ("de", "Lautstärke des Trophäentons"), ("it", "Volume del suono dei trofei"), ("pl", "Głośność dźwięku trofeum"), ("tr", "Kupa sesi seviyesi"), ("id", "Volume suara trofi")],
    ),
    (
        "The chime of an unlocked trophy. Also in the in-game menu (F1): Trophies > Notifications.",
        &[("zh", "解锁奖杯时的提示音。也可在游戏内菜单（F1）：奖杯 > 通知 中设置。"), ("pt", "O som de um troféu desbloqueado. Também no menu do jogo (F1): Troféus > Notificações."), ("es", "El sonido de un trofeo desbloqueado. También en el menú del juego (F1): Trofeos > Notificaciones."), ("cs", "Zvuk odemčené trofeje. Také v herním menu (F1): Trofeje > Oznámení."), ("ru", "Звук открытого трофея. Также в игровом меню (F1): Трофеи > Уведомления."), ("fr", "Le son d'un trophée débloqué. Aussi dans le menu en jeu (F1) : Trophées > Notifications."), ("de", "Der Ton einer freigeschalteten Trophäe. Auch im Spielmenü (F1): Trophäen > Benachrichtigungen."), ("it", "Il suono di un trofeo sbloccato. Anche nel menu di gioco (F1): Trofei > Notifiche."), ("pl", "Dźwięk odblokowanego trofeum. Także w menu gry (F1): Trofea > Powiadomienia."), ("tr", "Açılan bir kupanın sesi. Oyun içi menüde de var (F1): Kupalar > Bildirimler."), ("id", "Suara trofi yang terbuka. Juga ada di menu dalam game (F1): Trofi > Notifikasi.")],
    ),
    // Game > Online play (2026-12-01): a shadNet matching server.
    (
        "Online play through a matching server (Player Match rooms). Local: two games on this PC. Host: this PC runs the server for the LAN (port 31333 TCP/31334 UDP). Join: enter the host's address.",
        &[("zh", "通过匹配服务器进行在线对战（Player Match 房间）。本地：在本机运行两个游戏。主持：本机为局域网运行服务器（端口 31333 TCP / 31334 UDP）。加入：输入主持方的地址。"), ("pt", "Jogo online através de um servidor de emparelhamento (salas Player Match). Local: dois jogos neste PC. Anfitrião: este PC corre o servidor para a LAN (porta 31333 TCP/31334 UDP). Entrar: introduza o endereço do anfitrião."), ("es", "Juego en línea mediante un servidor de emparejamiento (salas Player Match). Local: dos partidas en este PC. Anfitrión: este PC ejecuta el servidor para la LAN (puerto 31333 TCP/31334 UDP). Unirse: introduce la dirección del anfitrión."), ("fr", "Jeu en ligne via un serveur d'appariement (salons Player Match). Local : deux parties sur ce PC. Hôte : ce PC fait tourner le serveur pour le réseau local (port 31333 TCP/31334 UDP). Rejoindre : saisissez l'adresse de l'hôte."), ("de", "Online-Spiel über einen Matchmaking-Server (Player-Match-Räume). Lokal: zwei Spiele auf diesem PC. Host: Dieser PC betreibt den Server für das LAN (Port 31333 TCP/31334 UDP). Beitreten: Adresse des Hosts eingeben."), ("it", "Gioco online tramite un server di matchmaking (stanze Player Match). Locale: due partite su questo PC. Host: questo PC esegue il server per la LAN (porta 31333 TCP/31334 UDP). Unisciti: inserisci l'indirizzo dell'host."), ("pl", "Gra online przez serwer kojarzenia (pokoje Player Match). Lokalnie: dwie gry na tym PC. Gospodarz: ten PC uruchamia serwer dla sieci LAN (port 31333 TCP/31334 UDP). Dołącz: podaj adres gospodarza."), ("ru", "Сетевая игра через сервер подбора (комнаты Player Match). Локально: две игры на этом ПК. Хост: этот ПК запускает сервер для локальной сети (порт 31333 TCP/31334 UDP). Присоединиться: укажите адрес хоста."), ("tr", "Eşleştirme sunucusu üzerinden çevrimiçi oyun (Player Match odaları). Yerel: bu bilgisayarda iki oyun. Sunucu: bu bilgisayar LAN için sunucuyu çalıştırır (31333 TCP/31334 UDP). Katıl: sunucunun adresini girin."), ("ja", "マッチングサーバー経由のオンライン対戦（Player Match ルーム）。ローカル：このPCで2つのゲーム。ホスト：このPCがLAN用サーバーを実行（ポート31333 TCP/31334 UDP）。参加：ホストのアドレスを入力。"), ("ko", "매칭 서버를 통한 온라인 플레이(Player Match 방). 로컬: 이 PC에서 두 게임. 호스트: 이 PC가 LAN용 서버를 실행(포트 31333 TCP/31334 UDP). 참가: 호스트 주소를 입력하세요."), ("id", "Bermain online melalui server pencocokan (ruang Player Match). Lokal: dua game di PC ini. Host: PC ini menjalankan server untuk LAN (port 31333 TCP/31334 UDP). Gabung: masukkan alamat host."), ("cs", "Online hra přes matchmakingový server (místnosti Player Match). Místně: dvě hry na tomto PC. Hostitel: toto PC spouští server pro LAN (port 31333 TCP/31334 UDP). Připojit: zadejte adresu hostitele."), ("ar", "لعب عبر الإنترنت من خلال خادم المطابقة (غرف Player Match). محلي: لعبتان على هذا الكمبيوتر. مضيف: هذا الكمبيوتر يشغّل الخادم للشبكة المحلية (المنفذ 31333 TCP/31334 UDP). انضمام: أدخل عنوان المضيف.")],
    ),
    (
        "The host PC's address (port 31333 when none is given); used by Join.",
        &[("zh", "主持方电脑的地址（未指定端口时使用 31333）；仅“加入”使用。"), ("pt", "O endereço do PC anfitrião (porta 31333 quando não indicada); usado por Entrar."), ("es", "La dirección del PC anfitrión (puerto 31333 si no se indica); la usa Unirse."), ("fr", "L'adresse du PC hôte (port 31333 si aucun n'est indiqué) ; utilisée par Rejoindre."), ("de", "Die Adresse des Host-PCs (Port 31333, wenn keiner angegeben ist); wird von Beitreten verwendet."), ("it", "L'indirizzo del PC host (porta 31333 se non indicata); usato da Unisciti."), ("pl", "Adres komputera gospodarza (port 31333, jeśli nie podano); używany przez Dołącz."), ("ru", "Адрес ПК-хоста (порт 31333, если не указан); используется командой «Присоединиться»."), ("tr", "Sunucu bilgisayarın adresi (belirtilmezse port 31333); Katıl tarafından kullanılır."), ("ja", "ホストPCのアドレス（ポート未指定時は31333）。「参加」で使用。"), ("ko", "호스트 PC 주소(포트를 생략하면 31333). '참가'에서 사용합니다."), ("id", "Alamat PC host (port 31333 bila tidak diberikan); dipakai oleh Gabung."), ("cs", "Adresa hostitelského PC (port 31333, pokud není uveden); používá Připojit."), ("ar", "عنوان الكمبيوتر المضيف (المنفذ 31333 إن لم يُحدد)؛ يستخدمه خيار الانضمام.")],
    ),
    // Game > Online play (2026-12-01): the row and choice labels beside the long notes.
    (
        "Online play",
        &[("zh", "在线对战"), ("pt", "Jogo online"), ("es", "Juego en línea"), ("fr", "Jeu en ligne"), ("de", "Online-Spiel"), ("it", "Gioco online"), ("pl", "Gra online"), ("ru", "Сетевая игра"), ("tr", "Çevrimiçi oyun"), ("ja", "オンライン対戦"), ("ko", "온라인 플레이"), ("id", "Main online"), ("cs", "Online hra"), ("ar", "اللعب عبر الإنترنت")],
    ),
    (
        "Server address (Join)",
        &[("zh", "服务器地址（加入）"), ("pt", "Endereço do servidor (Entrar)"), ("es", "Dirección del servidor (Unirse)"), ("fr", "Adresse du serveur (Rejoindre)"), ("de", "Serveradresse (Beitreten)"), ("it", "Indirizzo del server (Unisciti)"), ("pl", "Adres serwera (Dołącz)"), ("ru", "Адрес сервера (Присоединиться)"), ("tr", "Sunucu adresi (Katıl)"), ("ja", "サーバーアドレス（参加）"), ("ko", "서버 주소(참가)"), ("id", "Alamat server (Gabung)"), ("cs", "Adresa serveru (Připojit)"), ("ar", "عنوان الخادم (انضمام)")],
    ),
    (
        "Local (this PC)",
        &[("zh", "本地（本机）"), ("pt", "Local (este PC)"), ("es", "Local (este PC)"), ("fr", "Local (ce PC)"), ("de", "Lokal (dieser PC)"), ("it", "Locale (questo PC)"), ("pl", "Lokalnie (ten PC)"), ("ru", "Локально (этот ПК)"), ("tr", "Yerel (bu bilgisayar)"), ("ja", "ローカル（このPC）"), ("ko", "로컬(이 PC)"), ("id", "Lokal (PC ini)"), ("cs", "Místně (toto PC)"), ("ar", "محلي (هذا الكمبيوتر)")],
    ),
    (
        "Host (LAN)",
        &[("zh", "主持（局域网）"), ("pt", "Anfitrião (LAN)"), ("es", "Anfitrión (LAN)"), ("fr", "Hôte (LAN)"), ("de", "Host (LAN)"), ("it", "Host (LAN)"), ("pl", "Gospodarz (LAN)"), ("ru", "Хост (LAN)"), ("tr", "Sunucu (LAN)"), ("ja", "ホスト（LAN）"), ("ko", "호스트(LAN)"), ("id", "Host (LAN)"), ("cs", "Hostitel (LAN)"), ("ar", "مضيف (شبكة محلية)")],
    ),
    (
        "Join",
        &[("zh", "加入"), ("pt", "Entrar"), ("es", "Unirse"), ("fr", "Rejoindre"), ("de", "Beitreten"), ("it", "Unisciti"), ("pl", "Dołącz"), ("ru", "Присоединиться"), ("tr", "Katıl"), ("ja", "参加"), ("ko", "참가"), ("id", "Gabung"), ("cs", "Připojit"), ("ar", "انضمام")],
    ),
    // Controls wording without Diablo III's hero/combat/minigames example.
    (
        "How far a stick must move before the game sees it. Raise it if the camera or your mobile suit drifts by itself. 0% is the game's own stick. Applied when the game starts.",
        &[("pt", "Quanto o analógico precisa se mover para o jogo vê-lo. Aumente se a câmera ou o seu mobile suit se mover sozinho. 0% é o analógico do próprio jogo. Aplicado quando o jogo inicia."), ("zh", "摇杆需要移动多远游戏才能识别。如果镜头或你的机体自己漂移，就调高它。0% 是游戏自带的摇杆。游戏启动时应用。")],
    ),
    (
        "The second box of a row is an alternative input for the same button, and a third box appears once it is filled: keep Square on the left mouse button and add J and Keypad 4 for menus, for example. The × next to a box empties it, and the arrow puts the row back on its default with no alternatives.",
        &[("pt", "A segunda caixa de uma linha é uma entrada alternativa para o mesmo botão, e uma terceira caixa aparece quando ela é preenchida: mantenha Quadrado no botão esquerdo do mouse e adicione J e teclado numérico 4 para menus, por exemplo. O × ao lado de uma caixa a esvazia, e a seta devolve a linha ao padrão sem alternativas."), ("zh", "一行中的第二个框是同一按钮的替代输入，填好后会出现第三个框：例如把方块键保留在鼠标左键，并为菜单添加 J 和小键盘 4。框旁的 × 会清空它，箭头会把该行恢复为无替代输入的默认值。")],
    ),
    (
        "No LAN IPv4 address: connect this PC to the LAN (Wi-Fi or Ethernet), or use Join.",
        &[("pt", "Sem endereço IPv4 de LAN: ligue este PC à LAN (Wi-Fi ou Ethernet) ou use Entrar."), ("zh", "没有局域网 IPv4 地址：请将此 PC 连接到局域网（Wi-Fi 或以太网），或使用“加入”。")],
    ),
    // Game folder error with no region in it.
    (
        "Choose the game folder with eboot.bin.",
        &[("ar", "اختر مجلد اللعبة الذي يحتوي eboot.bin."), ("es", "Elige la carpeta del juego con eboot.bin."), ("pt", "Escolha a pasta do jogo com eboot.bin."), ("fr", "Choisissez le dossier du jeu contenant eboot.bin."), ("de", "Spielordner mit eboot.bin wählen."), ("it", "Scegli la cartella del gioco con eboot.bin."), ("pl", "Wybierz folder gry z eboot.bin."), ("ru", "Выберите папку игры с eboot.bin."), ("tr", "eboot.bin içeren oyun klasörünü seçin."), ("zh", "请选择包含 eboot.bin 的游戏文件夹。"), ("ja", "eboot.bin のあるゲームフォルダーを選択してください。"), ("ko", "eboot.bin이 있는 게임 폴더를 선택하세요."), ("id", "Pilih folder game dengan eboot.bin."), ("cs", "Vyberte složku hry s eboot.bin.")],
    ),
    // Network page (2026-12-01): server supervision, LAN hosts and room codes.
    (
        "A server is already running; the launcher did not start it.",
        &[("pt", "Já há um servidor em execução; o launcher não o iniciou."), ("zh", "已有服务器在运行；启动器未启动它。")],
    ),
    (
        "Account",
        &[("pt", "Conta"), ("zh", "账户")],
    ),
    (
        "Copy code",
        &[("pt", "Copiar código"), ("zh", "复制房间码")],
    ),
    (
        "Copy invite link",
        &[("pt", "Copiar link de convite"), ("zh", "复制邀请链接")],
    ),
    (
        "Generated codes are eight letters/digits (A–Z, 0–9); invites accept 4–16. Empty is the public lobby; players with the same code see the same rooms.",
        &[("pt", "Os códigos gerados têm oito letras/dígitos (A–Z, 0–9); convites aceitam 4–16. Vazio é o lobby público; jogadores com o mesmo código veem as mesmas salas."), ("zh", "生成的房间码为八个字母/数字（A–Z，0–9）；邀请接受 4–16 个。留空为公共大厅；使用相同房间码的玩家会看到相同的房间。")],
    ),
    (
        "Empty: the bundled gvnet-server with this mode's arguments. Use systemctl or podman for a dedicated host.",
        &[("pt", "Vazio: o gvnet-server incluído com os argumentos deste modo. Use systemctl ou podman para um servidor dedicado."), ("zh", "留空：使用随附的 gvnet-server，并带上此模式的参数。专用服务器请使用 systemctl 或 podman。")],
    ),
    (
        "Find hosts",
        &[("pt", "Procurar anfitriões"), ("zh", "查找主机")],
    ),
    (
        "Find LAN servers at launch",
        &[("pt", "Procurar servidores LAN ao iniciar"), ("zh", "启动时查找局域网服务器")],
    ),
    (
        "Sweeps the LAN once for GVNET matching servers when no local server runs. Off stops automatic scans and listening; Find hosts still works.",
        &[("pt", "Pesquisa a LAN uma vez por servidores de emparelhamento GVNET quando não há servidor local em execução. Desligado interrompe as pesquisas e a escuta automáticas; Find hosts continua a funcionar."), ("zh", "本地没有服务器运行时，在局域网中扫描一次 GVNET 匹配服务器。关闭后停止自动扫描和监听；Find hosts 仍可使用。")],
    ),
    (
        "Automatic LAN discovery is off. Find hosts still works.",
        &[("pt", "A descoberta automática de LAN está desligada. Find hosts continua a funcionar."), ("zh", "自动局域网发现已关闭。Find hosts 仍可使用。")],
    ),
    (
        "Looking for LAN servers…",
        &[("pt", "A procurar servidores LAN…"), ("zh", "正在查找局域网服务器……")],
    ),
    (
        "Using LAN server {} ({}).",
        &[("pt", "A usar o servidor LAN {} ({})."), ("zh", "正在使用局域网服务器 {}（{}）。")],
    ),
    (
        "LAN server {} ({}) will be used for PLAY.",
        &[("pt", "O servidor LAN {} ({}) será usado no PLAY."), ("zh", "PLAY 将使用局域网服务器 {}（{}）。")],
    ),
    (
        "Discovered {} LAN servers. PLAY will ask which one to use.",
        &[("pt", "Descobertos {} servidores LAN. O PLAY perguntará qual usar."), ("zh", "发现 {} 个局域网服务器。PLAY 会询问要使用哪一个。")],
    ),
    (
        "Discovered {} LAN servers.",
        &[("pt", "Descobertos {} servidores LAN."), ("zh", "发现 {} 个局域网服务器。")],
    ),
    (
        "Several LAN servers answered. Which one should PLAY use?",
        &[("pt", "Vários servidores LAN responderam. Qual deve o PLAY usar?"), ("zh", "多个局域网服务器已响应。PLAY 应使用哪一个？")],
    ),
    (
        "password-protected",
        &[("pt", "protegido por palavra-passe"), ("zh", "需要密码")],
    ),
    (
        "{} is password-protected. Enter its password in Server password and join it from the Network page.",
        &[("pt", "{} está protegido por palavra-passe. Introduza a palavra-passe em Server password e entre a partir da página Network."), ("zh", "{} 受密码保护。请在 Server password 中输入密码，并从 Network 页面加入。")],
    ),
    (
        "That LAN server is no longer answering. PLAY will look again.",
        &[("pt", "Esse servidor LAN já não responde. O PLAY voltará a procurar."), ("zh", "该局域网服务器不再响应。PLAY 会再次查找。")],
    ),
    (
        "More hosts are on the Network page.",
        &[("pt", "Há mais anfitriões na página Network."), ("zh", "Network 页面还有更多主机。")],
    ),
    (
        "Generate",
        &[("pt", "Gerar"), ("zh", "生成")],
    ),
    (
        "Hosts on your network",
        &[("pt", "Anfitriões na sua rede"), ("zh", "网络中的主机")],
    ),
    (
        "Invite links use this page when set.",
        &[("pt", "Os links de convite usam esta página quando definida."), ("zh", "设置后，邀请链接将使用此页面。")],
    ),
    (
        "Join address",
        &[("pt", "Endereço de entrada"), ("zh", "加入地址")],
    ),
    (
        "Join room {} on {}?",
        &[("pt", "Entrar na sala {} em {}?"), ("zh", "要加入 {}（位于 {}）的房间吗？")],
    ),
    (
        "Join web page",
        &[("pt", "Página web de entrada"), ("zh", "加入网页")],
    ),
    (
        "Join with code",
        &[("pt", "Entrar com código"), ("zh", "使用房间码加入")],
    ),
    (
        "Keep running after the game",
        &[("pt", "Continuar em execução após o jogo"), ("zh", "游戏结束后继续运行")],
    ),
    (
        "Local: two games on this PC. Host: this PC runs the LAN server. Join: a host address. Room code: internet play through the public host. shadNet: a real shadNet account.",
        &[("pt", "Local: dois jogos neste PC. Anfitrião: este PC executa o servidor da LAN. Entrar: um endereço de anfitrião. Código de sala: jogo na internet através do anfitrião público. shadNet: uma conta shadNet real."), ("zh", "本地：在本机运行两个游戏。主持：本机运行局域网服务器。加入：主机地址。房间码：通过公共主机进行网络对战。shadNet：真实的 shadNet 账户。")],
    ),
    (
        "Mode",
        &[("pt", "Modo"), ("zh", "模式")],
    ),
    (
        "Network",
        &[("pt", "Rede"), ("zh", "网络")],
    ),
    (
        "No host answered yet.",
        &[("pt", "Nenhum anfitrião respondeu ainda."), ("zh", "尚无主机响应。")],
    ),
    (
        "No log yet.",
        &[("pt", "Ainda sem registo."), ("zh", "尚无日志。")],
    ),
    (
        "Not probed yet.",
        &[("pt", "Ainda não verificado."), ("zh", "尚未检测。")],
    ),
    (
        "Optional; sent as the shadNet password.",
        &[("pt", "Opcional; enviada como a palavra-passe do shadNet."), ("zh", "可选；作为 shadNet 密码发送。")],
    ),
    (
        "P2P 3658",
        &[("pt", "Porta P2P 3658"), ("zh", "P2P 端口 3658")],
    ),
    (
        "Password",
        &[("pt", "Palavra-passe"), ("zh", "密码")],
    ),
    (
        "Public host",
        &[("pt", "Anfitrião público"), ("zh", "公共主机")],
    ),
    (
        "Restart",
        &[("pt", "Reiniciar"), ("zh", "重启")],
    ),
    (
        "Room",
        &[("pt", "Sala"), ("zh", "房间")],
    ),
    (
        "Room code",
        &[("pt", "Código de sala"), ("zh", "房间码"), ("ar", "رمز الغرفة")],
    ),
    (
        "Server",
        &[("pt", "Servidor"), ("zh", "服务器")],
    ),
    (
        "Server log",
        &[("pt", "Registo do servidor"), ("zh", "服务器日志")],
    ),
    (
        "Server name",
        &[("pt", "Nome do servidor"), ("zh", "服务器名称")],
    ),
    (
        "Server options",
        &[("pt", "Opções do servidor"), ("zh", "服务器选项")],
    ),
    (
        "Server password",
        &[("pt", "Palavra-passe do servidor"), ("zh", "服务器密码")],
    ),
    (
        "Servers, invite codes and hosts on your network.",
        &[("ar", "الخوادم ورموز الدعوة والمضيفون على شبكتك."), ("pt", "Servidores, códigos de convite e anfitriões na sua rede."), ("zh", "服务器、邀请码和网络中的主机。")],
    ),
    (
        "Shown in the LAN host list and /status.",
        &[("pt", "Mostrado na lista de anfitriões da LAN e em /status."), ("zh", "显示在局域网主机列表和 /status 中。")],
    ),
    (
        "Start command",
        &[("pt", "Comando de início"), ("zh", "启动命令")],
    ),
    (
        "Start server",
        &[("pt", "Iniciar servidor"), ("zh", "启动服务器")],
    ),
    (
        "Start server with the launcher",
        &[("pt", "Iniciar o servidor com o launcher"), ("zh", "随启动器启动服务器")],
    ),
    (
        "Status",
        &[("pt", "Estado"), ("zh", "状态")],
    ),
    (
        "Stop command",
        &[("pt", "Comando de paragem"), ("zh", "停止命令")],
    ),
    (
        "Stop server when the game exits",
        &[("pt", "Parar o servidor quando o jogo terminar"), ("zh", "游戏退出时停止服务器")],
    ),
    (
        "The host PC's address; port 31333 when none is given.",
        &[("pt", "O endereço do PC anfitrião; porta 31333 quando não indicada."), ("zh", "主机 PC 的地址；未指定端口时使用 31333。")],
    ),
    (
        "The launcher runs the standalone gvnet-server; it never embeds it. A server started elsewhere is left alone.",
        &[("pt", "O launcher executa o gvnet-server autónomo; nunca o incorpora. Um servidor iniciado noutro local é deixado em paz."), ("zh", "启动器运行独立的 gvnet-server；绝不会内嵌它。在别处启动的服务器不会被干预。")],
    ),
    (
        "The public matching server; room codes connect here.",
        &[("pt", "O servidor de emparelhamento público; os códigos de sala ligam aqui."), ("zh", "公共匹配服务器；房间码将在此连接。")],
    ),
    (
        "The server did not become ready in 5 seconds.",
        &[("pt", "O servidor não ficou pronto em 5 segundos."), ("zh", "服务器未能在 5 秒内就绪。")],
    ),
    (
        "The server did not start: {}. Start it on the Network page.",
        &[("pt", "O servidor não iniciou: {}. Inicie-o na página Rede."), ("zh", "服务器未能启动：{}。请在“网络”页面启动它。")],
    ),
    (
        "The server is not running. Start it on the Network page or turn on Start server with the launcher.",
        &[("pt", "O servidor não está em execução. Inicie-o na página Rede ou ative Iniciar o servidor com o launcher."), ("zh", "服务器未运行。请在“网络”页面启动它，或开启“随启动器启动服务器”。")],
    ),
    (
        "This PC",
        &[("pt", "Este PC"), ("zh", "本机")],
    ),
    (
        "This server is managed externally; stop it where it was started.",
        &[("pt", "Este servidor é gerido externamente; pare-o onde foi iniciado."), ("zh", "此服务器由外部管理；请在启动它的位置停止它。")],
    ),
    (
        "Token",
        &[("pt", "Token de acesso"), ("zh", "令牌")],
    ),
    (
        "Web server",
        &[("pt", "Servidor web"), ("zh", "Web 服务器")],
    ),
    (
        "Your address",
        &[("pt", "O seu endereço"), ("zh", "你的地址")],
    ),
    (
        "each player's router needs UDP 3658 for internet play",
        &[("pt", "o router de cada jogador precisa de UDP 3658 para jogar na internet"), ("zh", "每位玩家的路由器都需要为网络对战开放 UDP 3658")],
    ),
    (
        "shadNet",
        &[("pt", "Conta shadNet"), ("zh", "shadNet 账户")],
    ),
    (
        "the server",
        &[("pt", "o servidor"), ("zh", "服务器")],
    ),
    (
        "this room",
        &[("pt", "esta sala"), ("zh", "此房间")],
    ),
    // Network page (2026-12-01): address codes.
    (
        "Copy address code",
        &[("pt", "Copiar código de endereço"), ("zh", "复制地址码")],
    ),
    (
        "The address code starts with A-; the Join with code box accepts it.",
        &[("pt", "O código de endereço começa com A-; a caixa Entrar com código aceita-o."), ("zh", "地址码以 A- 开头；使用房间码加入的输入框可以接受它。")],
    ),
    (
        "Checking the server…",
        &[("pt", "A verificar o servidor…"), ("zh", "正在检查服务器……")],
    ),
    (
        "Local server",
        &[("pt", "Servidor local"), ("zh", "本地服务器")],
    ),
    (
        "LAN host",
        &[("pt", "Anfitrião LAN"), ("zh", "局域网主机")],
    ),
    (
        "Join server",
        &[("pt", "Servidor de entrada"), ("zh", "加入服务器")],
    ),
    (
        "not set",
        &[("pt", "não definido"), ("zh", "未设置")],
    ),
    (
        "Room-code server",
        &[("pt", "Servidor de código de sala"), ("zh", "房间码服务器")],
    ),
    (
        "Online play off",
        &[("pt", "Jogo online desligado"), ("zh", "在线游戏已关闭")],
    ),
    (
        "players",
        &[("pt", "jogadores"), ("zh", "玩家")],
    ),
    (
        "rooms",
        &[("pt", "salas"), ("zh", "房间")],
    ),
    (
        "LAN discovery",
        &[("pt", "Descoberta de LAN"), ("zh", "局域网发现")],
    ),
    (
        "Used for the LAN identity and profile 1.",
        &[("pt", "Usado para a identidade LAN e o perfil 1."), ("zh", "用于局域网身份和配置文件 1。")],
    ),
    (
        "P2P UDP 3658",
        &[("pt", "P2P UDP 3658 (porta)"), ("zh", "P2P UDP 3658（端口）")],
    ),
    (
        "Connection",
        &[("pt", "Ligação"), ("zh", "连接")],
    ),
    (
        "Local server running (launcher-managed).",
        &[("pt", "Servidor local em execução (gerido pelo launcher)."), ("zh", "本地服务器正在运行（由启动器管理）。")],
    ),
    (
        "Online play is off. LAN discovery stays available above.",
        &[("pt", "O jogo online está desligado. A descoberta de LAN continua disponível acima."), ("zh", "在线游戏已关闭。局域网发现仍可在上方使用。")],
    ),
    (
        "Local server settings",
        &[("pt", "Definições do servidor local"), ("zh", "本地服务器设置")],
    ),
    (
        "Bind",
        &[("pt", "Escuta"), ("zh", "监听地址")],
    ),
    (
        "Local play stays on this PC.",
        &[("pt", "O jogo local fica neste PC."), ("zh", "本地游戏仅在本机运行。")],
    ),
    (
        "Host settings",
        &[("pt", "Definições de anfitrião"), ("zh", "主机设置")],
    ),
    (
        "Host mode listens on every LAN interface.",
        &[("pt", "O modo anfitrião escuta em todas as interfaces LAN."), ("zh", "主持模式监听所有局域网接口。")],
    ),
    (
        "LAN announce",
        &[("pt", "Anúncio na LAN"), ("zh", "局域网广播")],
    ),
    (
        "On in Host mode",
        &[("pt", "Ativo no modo Anfitrião"), ("zh", "主持模式下开启")],
    ),
    (
        "gvnet-server broadcasts its presence for LAN discovery.",
        &[("pt", "O gvnet-server anuncia a sua presença para a descoberta na LAN."), ("zh", "gvnet-server 会广播自身以进行局域网发现。")],
    ),
    (
        "Join password",
        &[("pt", "Palavra-passe de entrada"), ("zh", "加入密码")],
    ),
    (
        "Sent to the host for sign-in; empty uses the local default.",
        &[("pt", "Enviada ao anfitrião para iniciar sessão; vazio usa o valor local predefinido."), ("zh", "发送给主机用于登录；留空使用本地默认值。")],
    ),
    (
        "Room password",
        &[("pt", "Palavra-passe da sala"), ("zh", "房间密码")],
    ),
    (
        "Sent to the public host for room sign-in; empty uses the local default.",
        &[("pt", "Enviada ao anfitrião público para entrar na sala; vazio usa o valor local predefinido."), ("zh", "发送给公共主机用于房间登录；留空使用本地默认值。")],
    ),
    (
        "Advanced server options",
        &[("pt", "Opções avançadas do servidor"), ("zh", "高级服务器选项")],
    ),
    (
        "Found the local server.",
        &[("pt", "Encontrei o servidor local."), ("zh", "已找到本地服务器。")],
    ),
    (
        "The server {} is not reachable. Start the game anyway?",
        &[("pt", "O servidor {} não está acessível. Iniciar o jogo mesmo assim?"), ("zh", "无法连接服务器 {}。仍要启动游戏吗？")],
    ),
    // Network page (2026-12-01): round-7 server settings and invites.
    (
        "Discovery port",
        &[("pt", "Porta de descoberta"), ("zh", "发现端口")],
    ),
    (
        "Empty: the bundled gvnet-server with this mode's arguments, run without a shell. A command typed here is a shell command (systemctl, podman...).",
        &[("pt", "Vazio: o gvnet-server incluído com os argumentos deste modo, executado sem shell. Um comando aqui é um comando de shell (systemctl, podman...)."), ("zh", "留空：使用随附的 gvnet-server，并带上此模式的参数，不经过 shell。在此输入的命令是 shell 命令（systemctl、podman...）。")],
    ),
    (
        "Empty: the launcher generates one per launch and keeps it local.",
        &[("pt", "Vazio: o launcher gera um por execução e mantém-no local."), ("zh", "留空：启动器每次启动时生成一个，并只在本地使用。")],
    ),
    (
        "HTTP /status; 0 disables it.",
        &[("pt", "HTTP /status; 0 desativa-o."), ("zh", "HTTP /status；0 表示禁用。")],
    ),
    (
        "Join the server {}?",
        &[("pt", "Entrar no servidor {}?"), ("zh", "要加入服务器 {} 吗？")],
    ),
    (
        "Optional; sent to the server through its environment, never its command line.",
        &[("pt", "Opcional; enviada ao servidor pelo ambiente, nunca pela linha de comandos."), ("zh", "可选；通过环境变量发送给服务器，绝不放在命令行中。")],
    ),
    (
        "Server port",
        &[("pt", "Porta do servidor"), ("zh", "服务器端口")],
    ),
    (
        "Start the server when PLAY needs it",
        &[("pt", "Iniciar o servidor quando o JOGAR precisar"), ("zh", "需要 PLAY 时启动服务器")],
    ),
    (
        "Starting the server…",
        &[("pt", "A iniciar o servidor…"), ("zh", "正在启动服务器…")],
    ),
    (
        "Status port",
        &[("pt", "Porta de estado"), ("zh", "状态端口")],
    ),
    (
        "Status token",
        &[("pt", "Token de estado"), ("zh", "状态令牌")],
    ),
    (
        "The game's TCP port; UDP is the next port.",
        &[("pt", "A porta TCP do jogo; o UDP é a porta seguinte."), ("zh", "游戏的 TCP 端口；UDP 为下一个端口。")],
    ),
    (
        "This server is managed externally; restart it where it was started.",
        &[("pt", "Este servidor é gerido externamente; reinicie-o onde foi iniciado."), ("zh", "此服务器由外部管理；请在启动它的位置重启。")],
    ),
    (
        "UDP port for hosts on your network.",
        &[("pt", "Porta UDP para anfitriões na sua rede."), ("zh", "网络中主机的 UDP 端口。")],
    ),
    (
        "the public server",
        &[("pt", "o servidor público"), ("zh", "公共服务器")],
    ),
    (
        "Used for a server you start yourself; the bundled server gets a fresh one per launch.",
        &[("pt", "Usado para um servidor que você mesmo inicia; o servidor incluído recebe um novo a cada execução."), ("zh", "用于你自己启动的服务器；随附服务器每次启动都会生成新的令牌。")],
    ),
    (
        "No public server configured — set Web server on the Network page.",
        &[("pt", "Nenhum servidor público configurado — defina o Web server na página Network."), ("zh", "未配置公共服务器——请在 Network 页面设置 Web server。")],
    ),
    (
        "Host",
        &[("ar", "مضيف"), ("pt", "Anfitrião"), ("zh", "主持")],
    ),
    (
        "Enter the host's room code",
        &[("ar", "أدخل رمز غرفة المضيف"), ("pt", "Introduza o código de sala do anfitrião"), ("zh", "输入主机的房间码")],
    ),
    (
        "Your invite code",
        &[("ar", "رمز الدعوة الخاص بك"), ("pt", "O seu código de convite"), ("zh", "你的邀请码")],
    ),
    (
        "Make an invite code",
        &[("ar", "أنشئ رمز دعوة"), ("pt", "Criar um código de convite"), ("zh", "创建邀请码")],
    ),
    (
        "Start hosting to get your invite code",
        &[("ar", "ابدأ الاستضافة للحصول على رمز الدعوة"), ("pt", "Comece a alojar para obter o seu código de convite"), ("zh", "开始主持以获取你的邀请码")],
    ),
    (
        "Enter invite code",
        &[("ar", "أدخل رمز الدعوة"), ("pt", "Introduzir código de convite"), ("zh", "输入邀请码")],
    ),
    (
        "Use code",
        &[("ar", "استخدم الرمز"), ("pt", "Usar código"), ("zh", "使用代码")],
    ),
    (
        "Enter an invite code first.",
        &[("ar", "أدخل رمز دعوة أولاً."), ("pt", "Introduza primeiro um código de convite."), ("zh", "请先输入邀请码。")],
    ),
    (
        "Could not open the browser: {}",
        &[("ar", "تعذّر فتح المتصفح: {}"), ("pt", "Não foi possível abrir o navegador: {}"), ("zh", "无法打开浏览器：{}")],
    ),
    (
        "Change invite code",
        &[("ar", "تغيير رمز الدعوة"), ("pt", "Alterar código de convite"), ("zh", "更改邀请码")],
    ),
    (
        "Enter the host's invite code",
        &[("ar", "أدخل رمز دعوة المضيف"), ("pt", "Introduza o código de convite do anfitrião"), ("zh", "输入主机的邀请码")],
    ),
    (
        "Server access code (inside your invite code)",
        &[("ar", "رمز الوصول إلى الخادم (داخل رمز الدعوة)"), ("pt", "Código de acesso ao servidor (dentro do seu código de convite)"), ("zh", "服务器访问码（包含在你的邀请码中）")],
    ),
    (
        "For running your own server; players normally only need the invite code.",
        &[("ar", "لتشغيل خادمك الخاص؛ يحتاج اللاعبون عادةً إلى رمز الدعوة فقط."), ("pt", "Para executar o seu próprio servidor; os jogadores normalmente só precisam do código de convite."), ("zh", "用于运行你自己的服务器；玩家通常只需要邀请码。")],
    ),
    (
        "Show",
        &[("ar", "إظهار"), ("pt", "Mostrar"), ("zh", "显示")],
    ),
    (
        "LAN players on Join + discovery don't need it; share your invite code with internet friends",
        &[("ar", "لا يحتاجه لاعبو LAN في الانضمام والاكتشاف؛ شارك رمز الدعوة مع أصدقاء الإنترنت"), ("pt", "Os jogadores LAN em Entrar + descoberta não precisam dele; partilhe o seu código de convite com amigos na internet"), ("zh", "局域网玩家在加入和发现时不需要它；请与互联网好友分享你的邀请码")],
    ),
    (
        "Connection stats only: peer counts, ping/jitter and frame pacing. No names, IP addresses or invite codes. On by default.",
        &[("ar", "إحصاءات الاتصال فقط: أعداد اللاعبين، بينغ/تذبذب، وإيقاع الإطارات. لا أسماء أو عناوين IP أو رموز دعوة. مفعّل افتراضيًا."), ("pt", "Apenas estatísticas de ligação: contagem de pares, ping/jitter e ritmo de fotogramas. Sem nomes, endereços IP ou códigos de convite. Ativado por predefinição."), ("zh", "仅连接统计：对等端数量、延迟/抖动和帧节奏。不含名称、IP 地址或邀请码。默认开启。")],
    ),
    (
        "Joining a private server? Enter its invite code.",
        &[("ar", "هل تنضم إلى خادم خاص؟ أدخل رمز الدعوة الخاص به."), ("pt", "A entrar num servidor privado? Introduza o código de convite."), ("zh", "加入私人服务器？请输入其邀请码。")],
    ),
    (
        "Regenerate your invite code? The server restarts and everyone must use the new invite code.",
        &[("ar", "إعادة إنشاء رمز الدعوة؟ يُعاد تشغيل الخادم ويجب على الجميع استخدام رمز الدعوة الجديد."), ("pt", "Regenerar o seu código de convite? O servidor reinicia e todos têm de usar o novo código de convite."), ("zh", "重新生成你的邀请码？服务器将重启，所有人都必须使用新的邀请码。")],
    ),
    (
        "Regenerate your invite code? The launcher does not manage this server, so restart it yourself; everyone must use the new invite code.",
        &[("ar", "إعادة إنشاء رمز الدعوة؟ لا يدير المشغّل هذا الخادم، لذا أعد تشغيله بنفسك؛ يجب على الجميع استخدام رمز الدعوة الجديد."), ("pt", "Regenerar o seu código de convite? O launcher não gere este servidor, por isso reinicie-o você mesmo; todos têm de usar o novo código de convite."), ("zh", "重新生成你的邀请码？启动器不管理此服务器，请自行重启；所有人都必须使用新的邀请码。")],
    ),
    (
        "Off: no online play. Host: this PC runs the server for LAN or internet friends. Join: a host address, or leave it empty to use a discovered LAN host. Invite codes are part of Host and Join.",
        &[("ar", "إيقاف: بلا لعب عبر الإنترنت. مضيف: هذا الكمبيوتر يشغّل الخادم للشبكة المحلية أو أصدقاء الإنترنت. انضمام: عنوان مضيف، أو اتركه فارغًا لاستخدام مضيف شبكة محلية مكتشف. رموز الدعوة جزء من المضيف والانضمام."), ("pt", "Desligado: sem jogo online. Anfitrião: este PC executa o servidor para a LAN ou amigos na internet. Entrar: um endereço de anfitrião, ou deixe vazio para usar um anfitrião LAN descoberto. Os códigos de convite fazem parte de Anfitrião e Entrar."), ("zh", "关闭：不进行在线游戏。主持：本机为局域网或互联网好友运行服务器。加入：输入主机地址，或留空以使用发现的局域网主机。邀请码属于主持和加入。")],
    ),
    (
        "Invite code cleared for the new host.",
        &[("ar", "تم مسح رمز الدعوة من أجل المضيف الجديد."), ("pt", "Código de convite apagado para o novo anfitrião."), ("zh", "已清除新主机的邀请码。")],
    ),
    (
        "Optional on LAN; LAN discovery fills it automatically. Internet hosts need it.",
        &[("ar", "اختياري على الشبكة المحلية؛ يملؤه اكتشاف الشبكة تلقائيًا. مضيفو الإنترنت يحتاجونه."), ("pt", "Opcional na LAN; a descoberta LAN preenche-o automaticamente. Anfitriões na internet precisam dele."), ("zh", "局域网可选；局域网发现会自动填入。互联网主机需要它。")],
    ),
    // Install from PKG: the library folder (Initial setup, Step 1 and Game > Folders).
    (
        "Install folder",
        &[
            ("zh", "安装文件夹"), ("pt", "Pasta de instalação"), ("es", "Carpeta de instalación"),
            ("pl", "Folder instalacji"), ("ru", "Папка установки"), ("cs", "Složka instalace"),
            ("fr", "Dossier d'installation"), ("de", "Installationsordner"), ("it", "Cartella di installazione"),
            ("tr", "Kurulum klasörü"), ("ja", "インストール先"), ("ko", "설치 폴더"), ("id", "Folder instalasi"),
        ],
    ),
    (
        "Where “Install from PKG…” extracts the game and add-ons. Leave empty for {}.",
        &[
            ("zh", "“从 PKG 安装…”将游戏和附加内容解压到此。留空则使用 {}。"),
            ("pt", "Onde “Instalar a partir de PKG…” extrai o jogo e os extras. Deixe vazio para {}."),
            ("es", "Dónde “Instalar desde PKG…” extrae el juego y los extras. Déjalo vacío para {}."),
            ("pl", "Gdzie „Zainstaluj z PKG…” rozpakowuje grę i dodatki. Pozostaw puste, aby użyć {}."),
            ("ru", "Куда «Установить из PKG…» распаковывает игру и дополнения. Оставьте пустым для {}."),
            ("cs", "Kam „Instalovat z PKG…” rozbalí hru a doplňky. Prázdné použije {}."),
        ],
    ),
    (
        "Choose the install folder",
        &[
            ("zh", "选择安装文件夹"), ("pt", "Escolher a pasta de instalação"), ("es", "Elegir la carpeta de instalación"),
            ("pl", "Wybierz folder instalacji"), ("ru", "Выберите папку установки"), ("cs", "Vyberte složku instalace"),
        ],
    ),
    (
        "The install folder {} could not be created: {}",
        &[
            ("zh", "无法创建安装文件夹 {}：{}"), ("pt", "Não foi possível criar a pasta de instalação {}: {}"),
            ("es", "No se pudo crear la carpeta de instalación {}: {}"),
            ("pl", "Nie można utworzyć folderu instalacji {}: {}"),
            ("ru", "Не удалось создать папку установки {}: {}"),
            ("cs", "Složku instalace {} nelze vytvořit: {}"),
        ],
    ),
    (
        "The install folder {} is not writable.",
        &[
            ("zh", "安装文件夹 {} 不可写。"), ("pt", "A pasta de instalação {} não permite gravação."),
            ("es", "La carpeta de instalación {} no se puede escribir."),
            ("pl", "Folder instalacji {} nie pozwala na zapis."),
            ("ru", "В папку установки {} нельзя записывать."),
            ("cs", "Do složky instalace {} nelze zapisovat."),
        ],
    ),
    (
        "The install folder {} is inside the launcher's own folder. Choose another folder.",
        &[
            ("zh", "安装文件夹 {} 位于启动器自己的文件夹内。请选择其他文件夹。"),
            ("pt", "A pasta de instalação {} está dentro da pasta do próprio launcher. Escolha outra."),
            ("es", "La carpeta de instalación {} está dentro de la carpeta del propio launcher. Elige otra."),
            ("pl", "Folder instalacji {} znajduje się w folderze samego launchera. Wybierz inny."),
            ("ru", "Папка установки {} находится внутри папки самого лаунчера. Выберите другую."),
            ("cs", "Složka instalace {} je uvnitř složky samotného launcheru. Vyberte jinou."),
        ],
    ),
    (
        "The install folder {} is a system folder. Choose another folder.",
        &[
            ("zh", "安装文件夹 {} 是系统文件夹。请选择其他文件夹。"),
            ("pt", "A pasta de instalação {} é uma pasta do sistema. Escolha outra."),
            ("es", "La carpeta de instalación {} es una carpeta del sistema. Elige otra."),
            ("pl", "Folder instalacji {} jest folderem systemowym. Wybierz inny."),
            ("ru", "Папка установки {} является системной. Выберите другую."),
            ("cs", "Složka instalace {} je systémová složka. Vyberte jinou."),
        ],
    ),
    (
        "The install folder {} must be an absolute path.",
        &[
            ("zh", "安装文件夹 {} 必须是绝对路径。"),
            ("pt", "A pasta de instalação {} deve ser um caminho absoluto."),
            ("es", "La carpeta de instalación {} debe ser una ruta absoluta."),
            ("pl", "Folder instalacji {} musi być ścieżką bezwzględną."),
            ("ru", "Папка установки {} должна быть абсолютным путём."),
            ("cs", "Složka instalace {} musí být absolutní cesta."),
        ],
    ),
    (
        "Not enough free space in {}: the PKG files need {}, but only {} is available.",
        &[
            ("zh", "{} 的可用空间不足：PKG 文件需要 {}，但只有 {} 可用。"),
            ("pt", "Espaço livre insuficiente em {}: os PKG precisam de {}, mas só há {}."),
            ("es", "No hay espacio libre suficiente en {}: los PKG necesitan {}, pero solo hay {}."),
            ("pl", "Za mało wolnego miejsca w {}: pliki PKG potrzebują {}, a dostępne jest tylko {}."),
            ("ru", "Недостаточно свободного места в {}: файлам PKG нужно {}, доступно только {}."),
            ("cs", "V {} není dostatek volného místa: soubory PKG potřebují {}, k dispozici je jen {}."),
        ],
    ),
    (
        "Could not check free space in {}: {}",
        &[
            ("zh", "无法检查 {} 的可用空间：{}"), ("pt", "Não foi possível verificar o espaço livre em {}: {}"),
            ("es", "No se pudo comprobar el espacio libre en {}: {}"),
            ("pl", "Nie można sprawdzić wolnego miejsca w {}: {}"),
            ("ru", "Не удалось проверить свободное место в {}: {}"),
            ("cs", "Nelze zjistit volné místo v {}: {}"),
        ],
    ),
    (
        "Optional on LAN; LAN discovery fills it automatically. Internet hosts need the 12- or 16-character room code, or an invite code.",
        &[("ar", "اختياري على الشبكة المحلية؛ يملؤه اكتشاف الشبكة تلقائيًا. مضيفو الإنترنت يحتاجون رمز غرفة من 12 أو 16 حرفًا، أو رمز دعوة."), ("pt", "Opcional na LAN; a descoberta LAN preenche-o automaticamente. Anfitriões na internet precisam do código de 12 ou 16 caracteres, ou de um código de convite."), ("zh", "局域网可选；局域网发现会自动填入。互联网主机需要 12 或 16 位房间代码，或邀请码。")],
    ),
    (
        "Room codes are 12 characters (old 16-character codes still work); empty is the public lobby.",
        &[("ar", "رموز الغرف من 12 حرفًا (الرموز القديمة من 16 حرفًا ما زالت تعمل)؛ فارغ يعني الردهة العامة."), ("pt", "Os códigos de sala têm 12 caracteres (os antigos de 16 ainda funcionam); vazio é o lobby público."), ("zh", "房间代码为 12 个字符（旧的 16 位代码仍然可用）；留空表示公共大厅。")],
    ),
    (
        "Enter the host's room code or invite code",
        &[("ar", "أدخل رمز غرفة المضيف أو رمز الدعوة"), ("pt", "Introduza o código da sala ou o código de convite do anfitrião"), ("zh", "输入主机的房间代码或邀请码")],
    ),
    (
        "This is an old 16-character room code. Make a new short room code (everyone must use the new code).",
        &[("ar", "هذا رمز غرفة قديم من 16 حرفًا. أنشئ رمزًا قصيرًا جديدًا (يجب أن يستخدم الجميع الرمز الجديد)."), ("pt", "Este é um código de sala antigo de 16 caracteres. Crie um novo código curto (todos têm de usar o novo código)."), ("zh", "这是旧的 16 位房间代码。请生成新的短代码（所有人都必须使用新代码）。")],
    ),
    (
        "Make a new short room code",
        &[("ar", "إنشاء رمز غرفة قصير جديد"), ("pt", "Criar um novo código curto"), ("zh", "生成新的短房间代码")],
    ),
    (
        "Invite code",
        &[("ar", "رمز الدعوة"), ("pt", "Código de convite"), ("zh", "邀请码")],
    ),
    (
        "Your public IP",
        &[("ar", "عنوان IP العام الخاص بك"), ("pt", "O seu IP público"), ("zh", "你的公网 IP")],
    ),
    (
        "Detected from the server or UPnP when available; set it if your router does not report it.",
        &[("ar", "يُكتشف من الخادم أو UPnP عند توفره؛ عيّنه إذا لم يبلّغ عنه الموجّه."), ("pt", "Detetado pelo servidor ou UPnP quando disponível; defina-o se o router não o comunicar."), ("zh", "服务器或 UPnP 可用时会检测；如果路由器未报告，请手动设置。")],
    ),
    (
        "Copy invite code",
        &[("ar", "نسخ رمز الدعوة"), ("pt", "Copiar código de convite"), ("zh", "复制邀请码")],
    ),
    (
        "Contains your public IP; share it only with people you'd give that to",
        &[("ar", "يحتوي على عنوان IP العام الخاص بك؛ شاركه فقط مع من ستعطيه هذا العنوان."), ("pt", "Contém o seu IP público; partilhe-o apenas com quem daria esse endereço."), ("zh", "包含你的公网 IP；只与你愿意告知该地址的人分享。")],
    ),
    (
        "Set your public IPv4 address to make an invite code.",
        &[("ar", "عيّن عنوان IPv4 العام الخاص بك لإنشاء رمز دعوة."), ("pt", "Defina o seu endereço IPv4 público para criar um código de convite."), ("zh", "设置你的公网 IPv4 地址以生成邀请码。")],
    ),
    (
        "That code doesn't check out. Look again at similar-looking characters (5/S, 2/Z, 8/B).",
        &[("ar", "هذا الرمز غير صحيح. تحقق مرة أخرى من الأحرف المتشابهة (5/S، 2/Z، 8/B)."), ("pt", "Esse código não confere. Veja outra vez os caracteres parecidos (5/S, 2/Z, 8/B)."), ("zh", "该代码校验不通过。请再检查相似字符（5/S、2/Z、8/B）。")],
    ),
    (
        "This invite uses a LAN-only address.",
        &[("ar", "تستخدم هذه الدعوة عنوان LAN فقط."), ("pt", "Este convite usa um endereço apenas LAN."), ("zh", "此邀请使用仅限 LAN 的地址。")],
    ),
    (
        "Custom port",
        &[("ar", "منفذ مخصص"), ("pt", "Porta personalizada"), ("zh", "自定义端口")],
    ),
    (
        "Invite code (20 characters)",
        &[("ar", "رمز الدعوة (20 حرفًا)"), ("pt", "Código de convite (20 caracteres)"), ("zh", "邀请码（20 个字符）")],
    ),
    (
        "or an A- address code",
        &[("ar", "أو رمز عنوان A-"), ("pt", "ou um código de endereço A-"), ("zh", "或 A- 地址码")],
    ),
    (
        "Ask the host for the port",
        &[("ar", "اسأل المضيف عن المنفذ"), ("pt", "Pergunte ao anfitrião qual é a porta"), ("zh", "向主机询问端口")],
    ),
    (
        "Enter a port from 1 to 65535.",
        &[("ar", "أدخل منفذًا من 1 إلى 65535."), ("pt", "Introduza uma porta de 1 a 65535."), ("zh", "请输入 1 到 65535 之间的端口。")],
    ),
    (
        "This invite points to a local network address ({}). It only works on the host's own network.",
        &[("ar", "تشير هذه الدعوة إلى عنوان شبكة محلية ({}). لا تعمل إلا على شبكة المضيف."), ("pt", "Este convite aponta para um endereço de rede local ({}). Só funciona na rede do anfitrião."), ("zh", "此邀请指向本地网络地址（{}）。仅可在主机所在的网络上使用。")],
    ),
    (
        "Private details are removed automatically, but please look the zip over before posting it publicly.",
        &[
            ("ar", "تُزال التفاصيل الخاصة تلقائيًا، لكن يُرجى مراجعة ملف ZIP قبل نشره علنًا."),
            ("pt", "Os detalhes privados são removidos automaticamente, mas revise o arquivo ZIP antes de publicá-lo publicamente."),
            ("zh", "隐私详情会自动移除，但公开发布前请检查压缩包。"),
        ],
    ),
    (
        "The server is not running. Start hosting first.",
        &[
            ("pt", "O servidor não está em execução. Inicie a hospedagem primeiro."),
            ("es", "El servidor no está en ejecución. Inicia el alojamiento primero."),
            ("zh", "服务器未运行。请先开始主持。"),
        ],
    ),
    (
        "Automatic port opening is off. Forward TCP {} and UDP {} (plus the P2P port {}) to this PC, or turn on UPnP.",
        &[
            ("pt", "A abertura automática de portas está desligada. Encaminhe TCP {} e UDP {} (mais a porta P2P {}) para este PC, ou ative o UPnP."),
            ("es", "La apertura automática de puertos está desactivada. Redirige TCP {} y UDP {} (más el puerto P2P {}) a este PC, o activa UPnP."),
            ("zh", "自动端口映射已关闭。请将 TCP {} 和 UDP {}（以及 P2P 端口 {}）转发到此电脑，或开启 UPnP。"),
        ],
    ),
    (
        "Ports opened on your router. Your invite code works for internet friends.",
        &[
            ("pt", "Portas abertas no seu roteador. Seu código de convite funciona para amigos na internet."),
            ("es", "Puertos abiertos en tu router. Tu código de invitación funciona para amigos en internet."),
            ("zh", "已在路由器上打开端口。你的邀请码可供互联网好友使用。"),
        ],
    ),
    (
        "The router opened the ports but did not report a public IPv4 address. Set your public IP above or check the router's WAN status.",
        &[
            ("pt", "O roteador abriu as portas, mas não informou um IPv4 público. Defina seu IP público acima ou verifique o estado da WAN no roteador."),
            ("es", "El router abrió los puertos pero no informó una IPv4 pública. Define tu IP pública arriba o revisa el estado WAN del router."),
            ("zh", "路由器已打开端口，但没有报告公网 IPv4 地址。请在上方设置你的公网 IP，或检查路由器的 WAN 状态。"),
        ],
    ),
    (
        "Your connection is behind carrier-grade NAT: the router's WAN address is private, so hosting over the internet won't work. Let someone else host, or use a VPN such as Tailscale.",
        &[
            ("pt", "Sua conexão está atrás de NAT de operadora (CGNAT): o endereço WAN do roteador é privado, então hospedar pela internet não vai funcionar. Deixe outra pessoa hospedar ou use uma VPN como o Tailscale."),
            ("es", "Tu conexión está detrás de NAT de operador (CGNAT): la dirección WAN del router es privada, así que alojar por internet no funcionará. Deja que otra persona aloje o usa una VPN como Tailscale."),
            ("zh", "你的网络位于运营商级 NAT（CGNAT）之后：路由器的 WAN 地址是私有的，因此无法通过互联网主持。请让其他人主持，或使用 Tailscale 之类的 VPN。"),
        ],
    ),
    (
        "Your router didn't open the port: UPnP is unavailable. Enable UPnP on the router or forward TCP {} and UDP {} (plus the P2P port {}) to this PC.",
        &[
            ("pt", "Seu roteador não abriu a porta: o UPnP não está disponível. Ative o UPnP no roteador ou encaminhe TCP {} e UDP {} (mais a porta P2P {}) para este PC."),
            ("es", "Tu router no abrió el puerto: UPnP no está disponible. Activa UPnP en el router o redirige TCP {} y UDP {} (más el puerto P2P {}) a este PC."),
            ("zh", "路由器没有打开端口：UPnP 不可用。请在路由器上开启 UPnP，或将 TCP {} 和 UDP {}（以及 P2P 端口 {}）转发到此电脑。"),
        ],
    ),
    (
        "Your router refused to open the port. Enable UPnP on the router or forward TCP {} and UDP {} (plus the P2P port {}) to this PC.",
        &[
            ("pt", "Seu roteador recusou abrir a porta. Ative o UPnP no roteador ou encaminhe TCP {} e UDP {} (mais a porta P2P {}) para este PC."),
            ("es", "Tu router rechazó abrir el puerto. Activa UPnP en el router o redirige TCP {} y UDP {} (más el puerto P2P {}) a este PC."),
            ("zh", "路由器拒绝打开端口。请在路由器上开启 UPnP，或将 TCP {} 和 UDP {}（以及 P2P 端口 {}）转发到此电脑。"),
        ],
    ),
];

fn ui_extra(lang: &str, en: &str) -> Option<&'static str> {
    UI_EXTRA
        .iter()
        .find(|(key, _)| *key == en)?
        .1
        .iter()
        .find(|(code, _)| *code == lang)
        .map(|(_, text)| *text)
}

/// The text in `lang`; the English text when there is no translation.
pub fn tr(lang: &str, en: &str) -> String {
    if let Some(base) = en.strip_suffix(WARN) {
        return tr(lang, base) + WARN;
    }
    lookup(lang, en)
        .filter(|text| !text.is_empty())
        .or_else(|| ui_extra(lang, en).map(str::to_string))
        .unwrap_or_else(|| {
            note_missing(lang, en);
            en.to_string()
        })
}

/// Translator aid: with `EXMBO_I18N_MISSING` set to a file, every text shown in English for
/// want of a translation is appended to it as `lang<TAB>text` (escaped as JSON).
fn note_missing(lang: &str, en: &str) {
    use std::io::Write;
    static FILE: OnceLock<Option<std::sync::Mutex<std::fs::File>>> = OnceLock::new();
    if lang == "en" {
        return;
    }
    let file = FILE.get_or_init(|| {
        let path = std::env::var_os("EXMBO_I18N_MISSING")?;
        let file = std::fs::OpenOptions::new()
            .create(true)
            .append(true)
            .open(path)
            .ok()?;
        Some(std::sync::Mutex::new(file))
    });
    if let Some(file) = file {
        if let Ok(mut file) = file.lock() {
            let quoted = serde_json::to_string(en).unwrap_or_default();
            let _ = writeln!(file, "{lang}\t{quoted}");
        }
    }
}

/// Translates `en`, then replaces each `{}` in order with `args`; extra `{}` stay.
pub fn tr_fmt(lang: &str, en: &str, args: &[&str]) -> String {
    let text = tr(lang, en);
    let mut out = String::with_capacity(text.len());
    let mut rest = text.as_str();
    let mut args = args.iter();
    while let Some(at) = rest.find("{}") {
        let Some(arg) = args.next() else { break };
        out.push_str(&rest[..at]);
        out.push_str(arg);
        rest = &rest[at + 2..];
    }
    out.push_str(rest);
    out
}

/// Text of the Trophies page in `lang`; English when there is none.
pub fn trophy_ui(lang: &str, en: &str) -> String {
    table()
        .trophies
        .ui
        .get(lang)
        .and_then(|ui| ui.get(en))
        .filter(|text| !text.is_empty())
        .cloned()
        .unwrap_or_else(|| en.to_string())
}

/// Launcher language for a Windows primary language id; `en` when unknown.
pub fn windows_language_code(primary: u32) -> &'static str {
    table()
        .windows_languages
        .get(&primary.to_string())
        .and_then(|code| LANGS.iter().copied().find(|lang| lang == code))
        .unwrap_or("en")
}

/// Language from `LC_ALL`, `LC_MESSAGES` or `LANG` (first two lowercase letters); `en` by default.
pub fn environment_language(env: &dyn Fn(&str) -> Option<String>) -> String {
    for name in ["LC_ALL", "LC_MESSAGES", "LANG"] {
        if let Some(value) = env(name) {
            let mut chars = value.chars();
            if let (Some(a), Some(b)) = (chars.next(), chars.next()) {
                if a.is_ascii_lowercase() && b.is_ascii_lowercase() {
                    return format!("{a}{b}");
                }
            }
        }
    }
    "en".to_string()
}

/// The system language: the Windows UI language, or the environment elsewhere.
pub fn system_language() -> String {
    if cfg!(windows) {
        return match platform::user_default_ui_language() {
            Some(id) => windows_language_code(id & 0x3ff).to_string(),
            None => "en".to_string(),
        };
    }
    environment_language(&|name| std::env::var(name).ok())
}

/// The launcher's language: the `ui_language` setting, or the system language when it is empty
/// (the "System" choice). `system` is only asked then.
pub fn launcher_language(ui_language: &str, system: impl FnOnce() -> String) -> String {
    if ui_language.is_empty() {
        system()
    } else {
        ui_language.to_string()
    }
}

pub fn is_rtl(lang: &str) -> bool {
    lang == "ar"
}

pub fn region_of(lang: &str) -> Region {
    match lang {
        "fr" | "de" | "it" | "pl" | "cs" | "ru" | "tr" => Region::Europe,
        "ar" | "zh" | "ja" | "ko" | "id" => Region::Asia,
        _ => Region::Americas,
    }
}

/// The language's own name; `English` for an unknown code.
pub fn native_name(lang: &str) -> &'static str {
    match lang {
        "ru" => "Русский",
        "ar" => "العربية",
        "es" => "Español",
        "pt" => "Português (Brasil)",
        "fr" => "Français",
        "de" => "Deutsch",
        "it" => "Italiano",
        "pl" => "Polski",
        "cs" => "Čeština",
        "tr" => "Türkçe",
        "zh" => "简体中文",
        "ja" => "日本語",
        "ko" => "한국어",
        "id" => "Bahasa Indonesia",
        _ => "English",
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn simplified_chinese_covers_rust_only_text_and_preserves_arguments() {
        for (en, _) in UI_EXTRA {
            let zh = tr("zh", en);
            assert!(!zh.is_empty() && zh != *en, "no zh for {en:?}");
            assert_eq!(en.matches("{}").count(), zh.matches("{}").count(), "{en}");
        }
        for key in [
            "Configure any control, in any order.",
            "Assigned input",
            "Cancel capture",
            "Menu confirmation",
            "{} lines kept",
        ] {
            assert_ne!(tr("zh", key), key);
        }
    }

    #[test]
    fn rust_only_strings_have_the_spec_translations() {
        assert_eq!(tr("pt", "Americas"), "Américas");
        assert_eq!(tr("pt", "Asia & Middle East"), "Ásia e Oriente Médio");
        assert_eq!(tr("ru", "Europe"), "Европа");
        assert_eq!(tr("de", "Americas"), "Americas");
        // A key of the JSON table still comes from it.
        assert_eq!(tr("pt", "Graphics"), "Gráficos");
    }

    #[test]
    fn every_rust_only_string_has_portuguese() {
        // Ruling R33: each string of the Rust launcher alone comes in English and Portuguese.
        for (en, _) in UI_EXTRA {
            let pt = tr("pt", en);
            assert!(!pt.is_empty() && pt != *en, "no pt for {en:?}");
        }
    }

    #[test]
    fn no_rust_only_string_is_a_key_of_the_table() {
        // `tr` reads the JSON table first: such an entry would never show.
        let table = table();
        let shadowed: Vec<&str> = UI_EXTRA
            .iter()
            .map(|(en, _)| *en)
            .filter(|en| table.keys.iter().any(|key| key == en))
            .collect();
        assert!(shadowed.is_empty(), "in assets/i18n.json: {shadowed:#?}");
    }

    #[test]
    fn no_rust_only_translation_is_shadowed_by_the_table() {
        // `lookup` reads the JSON's extra texts and positional table (and the Russian pairs)
        // before `UI_EXTRA`: a translation it already finds would never show.
        let shadowed: Vec<(&str, &str)> = UI_EXTRA
            .iter()
            .flat_map(|(en, texts)| texts.iter().map(move |(lang, _)| (*lang, *en)))
            .filter(|(lang, en)| lookup(lang, en).is_some_and(|text| !text.is_empty()))
            .collect();
        assert!(shadowed.is_empty(), "in assets/i18n.json: {shadowed:#?}");
    }

    #[test]
    fn embedded_table_parses() {
        let table = table();
        assert_eq!(table.keys.len(), 153);
        assert_eq!(table.translations.len(), 13);
    }

    #[test]
    fn portuguese_translates_graphics() {
        assert_eq!(tr("pt", "Graphics"), "Gráficos");
    }

    #[test]
    fn russian_uses_the_inline_pairs() {
        assert_eq!(tr("ru", "Graphics"), "Графика");
    }

    #[test]
    fn unknown_text_falls_back_to_english() {
        assert_eq!(tr("pt", "No such text"), "No such text");
        assert_eq!(tr("ru", "No such text"), "No such text");
        assert_eq!(tr("xx", "Graphics"), "Graphics");
    }

    #[test]
    fn warn_suffix_survives_translation() {
        let text = tr("pt", "Graphics  ⚠");
        assert!(text.starts_with("Gráficos"));
        assert!(text.ends_with("  ⚠"));
    }

    #[test]
    fn every_language_table_is_complete() {
        let table = table();
        for (lang, texts) in &table.translations {
            assert_eq!(texts.len(), table.keys.len(), "{lang}");
        }
    }

    #[test]
    fn tr_fmt_fills_placeholders_in_order() {
        let both = tr_fmt("en", "{} · game version {}", &["A", "1.0"]);
        assert_eq!(both, "A · game version 1.0");
        let one = tr_fmt("en", "{} · game version {}", &["A"]);
        assert_eq!(one, "A · game version {}");
    }

    #[test]
    fn trophies_fall_back_to_english() {
        assert_eq!(trophy_ui("pt", "Trophies"), "Troféus");
        assert_eq!(trophy_ui("en", "Trophies"), "Trophies");
    }

    #[test]
    fn windows_language_0x16_is_pt() {
        assert_eq!(windows_language_code(0x16), "pt");
        assert_eq!(windows_language_code(0x19), "ru");
        assert_eq!(windows_language_code(0x3f), "en");
    }

    #[test]
    fn environment_language_reads_the_first_set_variable() {
        let env = |name: &str| (name == "LANG").then(|| "pt_BR.UTF-8".to_string());
        assert_eq!(environment_language(&env), "pt");
        assert_eq!(environment_language(&|_| None), "en");
        assert_eq!(environment_language(&|_| Some("C".to_string())), "en");
    }

    #[test]
    fn regions_cover_all_15() {
        let mut seen = Vec::new();
        for region in [Region::Americas, Region::Europe, Region::Asia] {
            for lang in LANGS.iter().filter(|l| region_of(l) == region) {
                seen.push(*lang);
            }
        }
        seen.sort_unstable();
        let mut all = LANGS.to_vec();
        all.sort_unstable();
        assert_eq!(seen, all);
        assert_eq!(region_of("en"), Region::Americas);
        assert_eq!(region_of("tr"), Region::Europe);
        assert_eq!(region_of("id"), Region::Asia);
        assert!(is_rtl("ar") && !is_rtl("en"));
        assert_eq!(native_name("pt"), "Português (Brasil)");
    }

    #[test]
    fn every_version_menu_string_has_every_language() {
        const KEYS: [&str; 11] = [
            "Release",
            "Pre-release",
            "Releases",
            "Pre-releases",
            "new",
            "{} available",
            "Fetching…",
            "Could not fetch the versions",
            "No test builds",
            "No test builds for Linux",
            "This version is older than the installed one.",
        ];
        for en in KEYS {
            for lang in [
                "ar", "es", "pt", "fr", "de", "it", "pl", "cs", "tr", "zh", "ja", "ko", "id", "ru",
            ] {
                let text = tr(lang, en);
                assert!(!text.is_empty() && text != en, "no {lang} for {en:?}");
            }
        }
        assert_eq!(tr_fmt("pt", "{} available", &["2.7.0"]), "2.7.0 disponível");
        assert_eq!(tr("pt", "Pre-release"), "Pré-lançamento");
    }
}

#[cfg(test)]
mod hosting_message_tests {
    use super::*;

    #[test]
    fn the_hosting_messages_are_translated_to_portuguese() {
        for en in [
            "The server is not running. Start hosting first.",
            "Automatic port opening is off. Forward TCP {} and UDP {} (plus the P2P port {}) to this PC, or turn on UPnP.",
            "Ports opened on your router. Your invite code works for internet friends.",
            "The router opened the ports but did not report a public IPv4 address. Set your public IP above or check the router's WAN status.",
            "Your connection is behind carrier-grade NAT: the router's WAN address is private, so hosting over the internet won't work. Let someone else host, or use a VPN such as Tailscale.",
            "Your router didn't open the port: UPnP is unavailable. Enable UPnP on the router or forward TCP {} and UDP {} (plus the P2P port {}) to this PC.",
            "Your router refused to open the port. Enable UPnP on the router or forward TCP {} and UDP {} (plus the P2P port {}) to this PC.",
        ] {
            let pt = tr("pt", en);
            assert_ne!(pt, en, "no pt for {en:?}");
            assert!(!pt.is_empty());
            // The formatting placeholders survive translation.
            assert_eq!(pt.matches("{}").count(), en.matches("{}").count(), "{pt}");
        }
    }
}
