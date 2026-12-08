import Foundation

extension AppLanguage {
    // Stored as compact newline-delimited UTF-8 tables (one key list + one value
    // block per language) so Swift compiles a handful of static strings instead of
    // ~1,300 Dictionary literal insertions in __text.
    static let strings: [String: [String: String]] = {
        let keys = rawKeys.split(separator: "\n", omittingEmptySubsequences: false).map(String.init)
        var result: [String: [String: String]] = [:]
        result.reserveCapacity(rawTables.count)
        for (code, block) in rawTables {
            let values = block.split(separator: "\n", omittingEmptySubsequences: false)
            var table: [String: String] = [:]
            table.reserveCapacity(keys.count)
            for (key, value) in zip(keys, values) {
                table[key] = String(value)
            }
            result[code] = table
        }
        return result
    }()

    private static let rawKeys = """
    lang.system
    lang.tooltip
    menu.local
    menu.connected
    menu.looking
    menu.noPeers
    menu.controlling
    menu.unavailable
    menu.open
    menu.connectTailscale
    menu.checkUpdates
    menu.updateAvailable
    menu.quit
    status.connected
    status.ready
    status.setupNeeded
    status.offline
    perm.title
    perm.screenName
    perm.screenDesc
    perm.accessibilityName
    perm.accessibilityDesc
    perm.grant
    perm.granted
    share.title
    share.scanOrCopy
    share.connecting
    share.copied
    share.copyLink
    tailscale.httpsRequired
    tailscale.openConsole
    direct.title
    direct.active
    direct.inactive
    direct.noInterface
    direct.rotateHelp
    direct.portTooltip
    direct.portTitle
    direct.portApply
    direct.portHint
    direct.portInvalid
    devices.title
    devices.errorTitle
    devices.looking
    devices.emptyTitle
    devices.emptySub
    devices.controlling
    devices.online
    devices.offline
    devices.connect
    devices.connected
    devices.show
    footer.remoteUnlock
    footer.remoteUnlockHelp
    footer.launchAtLogin
    update.now
    update.later
    update.skip
    update.downloading
    update.verifying
    update.installing
    update.upToDateTitle
    update.upToDateBody
    update.checkFailedTitle
    update.ok
    update.alertTitle
    update.alertBody
    alert.openFailed
    alert.checkTailscale
    ai.copy
    ai.copied
    ai.directFailed
    ai.tailscaleFailed
    ai.updateFailed
    devices.wake
    devices.wakeSentVia
    devices.wakeFailed
    """

    private static let rawTables: [(String, String)] = [
        ("en", """
        System Default
        App & remote control language
        TailRemote · Local
        TailRemote · {count} connected
        Looking for desktops…
        No other TailRemote desktops online
        {name} · Controlling this Mac
        {name} · Unavailable
        Open TailRemote…
        Connect to Tailscale
        Check for Updates…
        Update Available (v{version})…
        Quit TailRemote
        {count} connected
        Ready
        Setup needed
        Offline
        macOS permissions needed
        Screen Recording
        View this Mac’s screen
        Accessibility
        Control mouse and keyboard
        Grant
        Granted
        Share This Mac
        Scan with your phone, or copy the link
        Connecting to Tailscale…
        Copied
        Copy Link
        Enable HTTPS Certificates in Tailscale Admin
        Open Console
        Direct Network
        All interfaces active · choose an address to share
        Also allow Wi-Fi, EasyTier, NetBird, or WireGuard
        No active IPv4 interface
        Reset access token and sign out existing browsers
        Click to change port
        Direct Network Port
        Apply
        1024-65535 (excluding 7443 and 17581)
        Enter a port between 1024 and 65535 (not 7443 or 17581).
        My Devices
        Could not load devices
        Looking for your other Macs…
        No other devices yet
        Open TailRemote on another Mac to connect in one click, or scan the QR code above from your phone.
        Controlling this Mac
        Online
        Offline
        Connect
        Connected
        Show
        Remote unlock
        Allow typing your password remotely on the macOS Lock Screen
        Launch at login
        Update Now
        Later
        Skip This Version
        Downloading v{version}… {pct}%
        Verifying update…
        Installing & restarting…
        You’re up to date
        TailRemote {version} is currently the newest version available.
        Update check failed
        OK
        A new version of TailRemote is available
        TailRemote {version} is now available (you have {current}).
        Could not open {name}
        Check that both devices are connected to Tailscale.
        Copy for AI
        Copied · Paste to AI
        Direct network couldn’t start on this port.
        Tailscale connection hit an unexpected issue.
        Couldn’t complete the update.
        Wake
        Wake packet sent via {host}
        Could not wake device
        """),
        ("zh-Hans", """
        跟随系统
        应用与远程控制界面语言
        TailRemote · 仅本地
        TailRemote · {count} 个已连接
        正在查找设备…
        暂无其他在线 TailRemote 设备
        {name} · 正在控制此 Mac
        {name} · 不可用
        打开 TailRemote…
        连接 Tailscale
        检查更新…
        发现新版本 (v{version})…
        退出 TailRemote
        {count} 个已连接
        就绪
        待授权
        离线
        需要 macOS 权限
        屏幕录制
        查看此 Mac 的屏幕画面
        辅助功能
        远程控制鼠标与键盘
        去授权
        已授权
        共享此 Mac
        用手机扫码，或复制链接
        正在连接 Tailscale…
        已复制
        复制链接
        请在 Tailscale 控制台开启 HTTPS 证书
        打开控制台
        直连网络
        所有网卡已启用 · 选择要分享的地址
        同时支持 Wi-Fi、EasyTier、NetBird 或 WireGuard
        无可用 IPv4 网卡
        重置访问令牌并注销已登录的浏览器
        点击修改端口
        直连网络端口
        应用
        1024-65535（不含 7443 与 17581）
        请输入 1024 至 65535 之间的端口（不能为 7443 或 17581）。
        我的设备
        无法加载设备
        正在查找其他设备…
        暂无其他设备
        在另一台电脑打开 TailRemote 即可一键连接，或用手机扫描上方二维码。
        正在控制此 Mac
        在线
        离线
        连接
        已连接
        切换
        远程解锁
        允许在 macOS 锁屏界面远程输入密码
        开机自启
        立即更新
        稍后提醒
        跳过此版本
        正在下载 v{version}… {pct}%
        正在校验安装包…
        正在安装并重启…
        已是最新版本
        TailRemote {version} 已是当前最新版本。
        检查更新失败
        好
        发现新版 TailRemote
        TailRemote {version} 已发布（当前版本 {current}）。
        无法打开 {name}
        请确认两台设备均已连接到 Tailscale。
        复制给 AI 排错
        已复制 · 粘贴给 AI
        局域网直连无法在此端口启动。
        Tailscale 连接遇到异常。
        无法完成更新。
        唤醒
        已通过 {host} 发送唤醒包
        无法唤醒设备
        """),
        ("zh-Hant", """
        跟隨系統
        應用程式與遠端控制介面語言
        TailRemote · 僅本機
        TailRemote · {count} 個已連線
        正在搜尋裝置…
        目前無其他線上 TailRemote 裝置
        {name} · 正在控制此 Mac
        {name} · 無法使用
        開啟 TailRemote…
        連線至 Tailscale
        檢查更新…
        有新版本可用 (v{version})…
        結束 TailRemote
        {count} 個已連線
        就緒
        待授權
        離線
        需要 macOS 權限
        螢幕錄製
        檢視此 Mac 的螢幕畫面
        輔助使用
        遠端控制滑鼠與鍵盤
        前往授權
        已授權
        分享此 Mac
        用手機掃碼，或複製連結
        正在連線至 Tailscale…
        已複製
        複製連結
        請在 Tailscale 控制台開啟 HTTPS 憑證
        開啟控制台
        直連網路
        所有介面已啟用 · 選擇要分享的位址
        同時支援 Wi-Fi、EasyTier、NetBird 或 WireGuard
        無可用 IPv4 介面
        重設存取權杖並登出現有瀏覽器
        點擊變更連接埠
        直連網路連接埠
        套用
        1024-65535（不含 7443 與 17581）
        請輸入 1024 至 65535 之間的連接埠（不可為 7443 或 17581）。
        我的裝置
        無法載入裝置
        正在搜尋其他裝置…
        尚無其他裝置
        在另一台電腦開啟 TailRemote 即可一鍵連線，或用手機掃描上方 QR 碼。
        正在控制此 Mac
        線上
        離線
        連線
        已連線
        切換
        遠端解鎖
        允許在 macOS 鎖定畫面遠端輸入密碼
        登入時啟動
        立即更新
        稍後提醒
        略過此版本
        正在下載 v{version}… {pct}%
        正在驗證更新…
        正在安裝並重新啟動…
        已是最新版本
        TailRemote {version} 已是目前最新版本。
        檢查更新失敗
        好
        有新版 TailRemote 可用
        TailRemote {version} 已推出（目前版本 {current}）。
        無法開啟 {name}
        請確認兩台裝置皆已連線至 Tailscale。
        複製給 AI 排錯
        已複製 · 貼給 AI
        區域網路直連無法在此連接埠啟動。
        Tailscale 連線遇到異常。
        無法完成更新。
        喚醒
        已透過 {host} 傳送喚醒封包
        無法喚醒裝置
        """),
        ("ja", """
        システムに従う
        アプリおよびリモート操作 UI の言語
        TailRemote · ローカル
        TailRemote · {count} 件接続中
        デバイスを検索中…
        他にオンラインの TailRemote デバイスはありません
        {name} · この Mac を操作中
        {name} · 利用不可
        TailRemote を開く…
        Tailscale に接続
        アップデートを確認…
        アップデートあり (v{version})…
        TailRemote を終了
        {count} 件接続中
        準備完了
        設定が必要
        オフライン
        macOS の権限が必要です
        画面収録
        この Mac の画面を表示
        アクセシビリティ
        マウスとキーボードを操作
        許可
        許可済み
        この Mac を共有
        スマホでスキャンするか、リンクをコピー
        Tailscale に接続中…
        コピー済み
        リンクをコピー
        Tailscale 管理画面で HTTPS 証明書を有効にしてください
        管理画面を開く
        ダイレクト接続
        全インターフェース有効 · 共有するアドレスを選択
        Wi-Fi、EasyTier、NetBird、WireGuard にも対応
        有効な IPv4 インターフェースがありません
        アクセストークンをリセットし既存ブラウザを切断
        クリックしてポートを変更
        ダイレクトネットワークポート
        適用
        1024-65535（7443 と 17581 を除く）
        1024〜65535 のポートを入力してください（7443・17581 は不可）。
        マイデバイス
        デバイスを読み込めませんでした
        他のデバイスを検索中…
        他のデバイスがまだありません
        別の Mac で TailRemote を開いてワンクリック接続するか、上の QR コードをスキャンしてください。
        この Mac を操作中
        オンライン
        オフライン
        接続
        接続済み
        表示
        リモートロック解除
        macOS のロック画面でリモートからパスワード入力を許可
        ログイン時に起動
        今すぐ更新
        後で
        このバージョンをスキップ
        v{version} をダウンロード中… {pct}%
        アップデートを検証中…
        インストールして再起動中…
        最新バージョンです
        TailRemote {version} は現在最新です。
        アップデート確認に失敗しました
        OK
        TailRemote の新しいバージョンがあります
        TailRemote {version} が利用可能です（現在 {current}）。
        {name} を開けませんでした
        両方のデバイスが Tailscale に接続されているか確認してください。
        AI にコピーして診断
        コピー済み · AI に貼り付け
        このポートでダイレクト接続を開始できませんでした。
        Tailscale の接続で予期しないエラーが発生しました。
        アップデートを完了できませんでした。
        スリープ解除
        {host} 経由でウェイクパケットを送信しました
        デバイスをスリープ解除できませんでした
        """),
        ("ko", """
        시스템 기본값
        앱 및 원격 제어 언어
        TailRemote · 로컬
        TailRemote · {count}개 연결됨
        데스크톱 검색 중…
        온라인 상태인 다른 TailRemote 기기가 없습니다
        {name} · 이 Mac 제어 중
        {name} · 사용 불가
        TailRemote 열기…
        Tailscale 연결
        업데이트 확인…
        업데이트 가능 (v{version})…
        TailRemote 종료
        {count}개 연결됨
        준비됨
        설정 필요
        오프라인
        macOS 권한 필요
        화면 기록
        이 Mac 화면 보기
        손쉬운 사용
        마우스 및 키보드 제어
        허용
        허용됨
        이 Mac 공유
        휴대폰으로 스캔하거나 링크 복사
        Tailscale에 연결 중…
        복사됨
        링크 복사
        Tailscale 관리 콘솔에서 HTTPS 인증서를 활성화하세요
        콘솔 열기
        직접 네트워크
        모든 인터페이스 활성 · 공유할 주소 선택
        Wi-Fi, EasyTier, NetBird 또는 WireGuard 허용
        활성 IPv4 인터페이스 없음
        액세스 토큰 재설정 및 기존 브라우저 로그아웃
        클릭하여 포트 변경
        직접 네트워크 포트
        적용
        1024-65535 (7443, 17581 제외)
        1024~65535 사이의 포트를 입력하세요 (7443, 17581 제외).
        내 기기
        기기를 불러올 수 없음
        다른 Mac 검색 중…
        다른 기기가 아직 없습니다
        다른 Mac에서 TailRemote를 열어 원클릭으로 연결하거나 위 QR 코드를 스캔하세요.
        이 Mac 제어 중
        온라인
        오프라인
        연결
        연결됨
        전환
        원격 잠금 해제
        macOS 잠금 화면에서 원격으로 암호 입력 허용
        로그인 시 실행
        지금 업데이트
        나중에
        이 버전 건너뛰기
        v{version} 다운로드 중… {pct}%
        업데이트 확인 중…
        설치 및 재시작 중…
        최신 버전입니다
        TailRemote {version}은(는) 현재 최신 버전입니다.
        업데이트 확인 실패
        확인
        새 버전의 TailRemote가 있습니다
        TailRemote {version}을(를) 사용할 수 있습니다 (현재 {current}).
        {name}을(를) 열 수 없습니다
        두 기기가 모두 Tailscale에 연결되어 있는지 확인하세요.
        AI에 복사하여 해결
        복사됨 · AI에 붙여넣기
        이 포트에서 직접 연결을 시작할 수 없습니다.
        Tailscale 연결 중 예기치 않은 문제가 발생했습니다.
        업데이트를 완료할 수 없습니다.
        깨우기
        {host}을(를) 통해 깨우기 패킷을 보냈습니다
        기기를 깨울 수 없습니다
        """),
        ("de", """
        Systemstandard
        Sprache für App & Fernsteuerung
        TailRemote · Lokal
        TailRemote · {count} verbunden
        Suche Desktops…
        Keine weiteren TailRemote-Geräte online
        {name} · Steuert diesen Mac
        {name} · Nicht verfügbar
        TailRemote öffnen…
        Mit Tailscale verbinden
        Nach Updates suchen…
        Update verfügbar (v{version})…
        TailRemote beenden
        {count} verbunden
        Bereit
        Einrichtung
        Offline
        macOS-Berechtigungen erforderlich
        Bildschirmaufnahme
        Bildschirm anzeigen
        Bedienungshilfen
        Maus & Tastatur steuern
        Erlauben
        Erlaubt
        Diesen Mac teilen
        Mit dem Handy scannen oder Link kopieren
        Verbinde mit Tailscale…
        Kopiert
        Link kopieren
        HTTPS-Zertifikate in der Tailscale-Konsole aktivieren
        Konsole öffnen
        Direktnetzwerk
        Alle Schnittstellen aktiv · Adresse zum Teilen wählen
        Auch WLAN, EasyTier, NetBird oder WireGuard zulassen
        Keine aktive IPv4-Schnittstelle
        Zugriffstoken zurücksetzen und aktive Browser abmelden
        Klicken zum Ändern des Ports
        Direct-Network-Port
        Anwenden
        1024-65535 (ohne 7443 und 17581)
        Gib einen Port zwischen 1024 und 65535 ein (nicht 7443 oder 17581).
        Meine Geräte
        Geräte konnten nicht geladen werden
        Suche nach anderen Macs…
        Noch keine anderen Geräte
        Öffnen Sie TailRemote auf einem anderen Mac oder scannen Sie den QR-Code oben.
        Steuert diesen Mac
        Online
        Offline
        Verbinden
        Verbunden
        Anzeigen
        Fernentsperrung
        Passworteingabe auf dem macOS-Sperrbildschirm erlauben
        Beim Start öffnen
        Jetzt aktualisieren
        Später
        Version überspringen
        Lade v{version}… {pct}%
        Überprüfe Update…
        Installiere & starte neu…
        Aktuell
        TailRemote {version} ist die neueste Version.
        Update-Prüfung fehlgeschlagen
        OK
        Eine neue Version von TailRemote ist verfügbar
        TailRemote {version} ist verfügbar (installiert: {current}).
        {name} konnte nicht geöffnet werden
        Prüfe, ob beide Geräte mit Tailscale verbunden sind.
        Für KI kopieren
        Kopiert · In KI einfügen
        Direktverbindung konnte auf diesem Port nicht gestartet werden.
        Bei der Tailscale-Verbindung ist ein Fehler aufgetreten.
        Das Update konnte nicht abgeschlossen werden.
        Aufwecken
        Wake-Paket über {host} gesendet
        Gerät konnte nicht aufgeweckt werden
        """),
        ("fr", """
        Langue du système
        Langue de l’app et du contrôle distant
        TailRemote · Local
        TailRemote · {count} connecté(s)
        Recherche d’appareils…
        Aucun autre appareil TailRemote en ligne
        {name} · Contrôle ce Mac
        {name} · Indisponible
        Ouvrir TailRemote…
        Se connecter à Tailscale
        Rechercher des mises à jour…
        Mise à jour disponible (v{version})…
        Quitter TailRemote
        {count} connecté(s)
        Prêt
        Configuration
        Hors ligne
        Autorisations macOS requises
        Enregistrement d’écran
        Afficher l’écran de ce Mac
        Accessibilité
        Contrôler souris et clavier
        Autoriser
        Autorisé
        Partager ce Mac
        Scannez avec votre téléphone ou copiez le lien
        Connexion à Tailscale…
        Copié
        Copier le lien
        Activez les certificats HTTPS dans la console Tailscale
        Ouvrir la console
        Réseau direct
        Toutes les interfaces actives · choisissez une adresse
        Autoriser aussi Wi-Fi, EasyTier, NetBird ou WireGuard
        Aucune interface IPv4 active
        Réinitialiser le jeton et déconnecter les navigateurs
        Cliquer pour modifier le port
        Port du réseau direct
        Appliquer
        1024-65535 (hors 7443 et 17581)
        Saisissez un port entre 1024 et 65535 (hors 7443 et 17581).
        Mes appareils
        Impossible de charger les appareils
        Recherche d’autres Mac…
        Aucun autre appareil
        Ouvrez TailRemote sur un autre Mac ou scannez le QR code ci-dessus.
        Contrôle ce Mac
        En ligne
        Hors ligne
        Connecter
        Connecté
        Afficher
        Déverrouillage distant
        Autoriser la saisie du mot de passe sur l’écran verrouillé
        Ouvrir au démarrage
        Mettre à jour
        Plus tard
        Ignorer cette version
        Téléchargement v{version}… {pct}%
        Vérification…
        Installation et redémarrage…
        À jour
        TailRemote {version} est la dernière version disponible.
        Échec de la vérification
        OK
        Une nouvelle version de TailRemote est disponible
        TailRemote {version} est disponible (version actuelle : {current}).
        Impossible d’ouvrir {name}
        Vérifiez que les deux appareils sont connectés à Tailscale.
        Copier pour l’IA
        Copié · Coller dans l’IA
        La connexion directe n’a pas pu démarrer sur ce port.
        La connexion Tailscale a rencontré une erreur inattendue.
        Impossible de terminer la mise à jour.
        Réveiller
        Paquet d’éveil envoyé via {host}
        Impossible de réveiller l’appareil
        """),
        ("es", """
        Idioma del sistema
        Idioma de la app y del control remoto
        TailRemote · Local
        TailRemote · {count} conectado(s)
        Buscando equipos…
        No hay otros equipos TailRemote en línea
        {name} · Controlando este Mac
        {name} · No disponible
        Abrir TailRemote…
        Conectar a Tailscale
        Buscar actualizaciones…
        Actualización disponible (v{version})…
        Salir de TailRemote
        {count} conectado(s)
        Listo
        Configuración
        Sin conexión
        Se requieren permisos de macOS
        Grabación de pantalla
        Ver la pantalla de este Mac
        Accesibilidad
        Controlar ratón y teclado
        Permitir
        Permitido
        Compartir este Mac
        Escanea con tu teléfono o copia el enlace
        Conectando a Tailscale…
        Copiado
        Copiar enlace
        Activa los certificados HTTPS en la consola de Tailscale
        Abrir consola
        Red directa
        Todas las interfaces activas · elige una dirección
        Permitir también Wi-Fi, EasyTier, NetBird o WireGuard
        Sin interfaz IPv4 activa
        Restablecer token y cerrar sesiones activas
        Haz clic para cambiar el puerto
        Puerto de red directa
        Aplicar
        1024-65535 (excepto 7443 y 17581)
        Introduce un puerto entre 1024 y 65535 (no 7443 ni 17581).
        Mis dispositivos
        No se pudieron cargar los dispositivos
        Buscando otros Mac…
        Aún no hay otros dispositivos
        Abre TailRemote en otro Mac o escanea el código QR de arriba con tu teléfono.
        Controlando este Mac
        En línea
        Sin conexión
        Conectar
        Conectado
        Mostrar
        Desbloqueo remoto
        Permitir escribir la contraseña en la pantalla bloqueada de macOS
        Iniciar al encender
        Actualizar ahora
        Más tarde
        Omitir esta versión
        Descargando v{version}… {pct}%
        Verificando actualización…
        Instalando y reiniciando…
        Estás al día
        TailRemote {version} es la versión más reciente.
        Error al buscar actualizaciones
        Aceptar
        Hay una nueva versión de TailRemote disponible
        TailRemote {version} ya está disponible (tienes {current}).
        No se pudo abrir {name}
        Comprueba que ambos dispositivos estén conectados a Tailscale.
        Copiar para IA
        Copiado · Pegar en IA
        No se pudo iniciar la conexión directa en este puerto.
        La conexión de Tailscale encontró un error inesperado.
        No se pudo completar la actualización.
        Despertar
        Paquete de activación enviado mediante {host}
        No se pudo despertar el dispositivo
        """),
        ("pt", """
        Padrão do sistema
        Idioma do app e do controle remoto
        TailRemote · Local
        TailRemote · {count} conectado(s)
        Procurando computadores…
        Nenhum outro computador TailRemote online
        {name} · Controlando este Mac
        {name} · Indisponível
        Abrir TailRemote…
        Conectar ao Tailscale
        Verificar atualizações…
        Atualização disponível (v{version})…
        Sair do TailRemote
        {count} conectado(s)
        Pronto
        Configurar
        Offline
        Permissões do macOS necessárias
        Gravação de Tela
        Ver a tela deste Mac
        Acessibilidade
        Controlar mouse e teclado
        Permitir
        Permitido
        Compartilhar este Mac
        Escaneie com seu celular ou copie o link
        Conectando ao Tailscale…
        Copiado
        Copiar link
        Ative os certificados HTTPS no console do Tailscale
        Abrir console
        Rede direta
        Todas as interfaces ativas · escolha um endereço
        Permitir também Wi-Fi, EasyTier, NetBird ou WireGuard
        Nenhuma interface IPv4 ativa
        Redefinir token de acesso e desconectar navegadores
        Clique para alterar a porta
        Porta de rede direta
        Aplicar
        1024-65535 (exceto 7443 e 17581)
        Digite uma porta entre 1024 e 65535 (não 7443 nem 17581).
        Meus dispositivos
        Não foi possível carregar os dispositivos
        Procurando seus outros Macs…
        Nenhum outro dispositivo ainda
        Abra o TailRemote em outro Mac para conectar com um clique, ou escaneie o código QR acima.
        Controlando este Mac
        Online
        Offline
        Conectar
        Conectado
        Mostrar
        Desbloqueio remoto
        Permitir digitar sua senha na tela bloqueada do macOS
        Iniciar com o sistema
        Atualizar agora
        Depois
        Ignorar esta versão
        Baixando v{version}… {pct}%
        Verificando atualização…
        Instalando e reiniciando…
        Você está atualizado
        TailRemote {version} já é a versão mais recente.
        Falha ao verificar atualizações
        OK
        Uma nova versão do TailRemote está disponível
        TailRemote {version} já está disponível (você tem {current}).
        Não foi possível abrir {name}
        Verifique se ambos os dispositivos estão conectados ao Tailscale.
        Copiar para IA
        Copiado · Colar na IA
        Não foi possível iniciar a conexão direta nesta porta.
        A conexão do Tailscale encontrou um erro inesperado.
        Não foi possível concluir a atualização.
        Acordar
        Pacote de ativação enviado via {host}
        Não foi possível acordar o dispositivo
        """),
    ]
}
