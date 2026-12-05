# Instalar y usar fbtop

Se recomienda compilar fbtop en la misma máquina donde se va a ejecutar. Un binario
compilado en otro equipo solo funciona si ese equipo tiene una glibc y versiones de
bibliotecas compatibles.

## Requisitos

CMake 3.20 o superior y un compilador C++20 (GCC 11 o un Clang reciente). Con eso
basta para Debian 12 en adelante, Rocky/RHEL 9, Fedora actual y Arch, y también
debería bastar para Ubuntu 22.04 en adelante. Debian 11 y Ubuntu 20.04 son demasiado
antiguos. Se ha comprobado que compila sin problemas en Fedora, Rocky 9 y Debian.

## Dependencias

libdrm, libinput, libudev, libxkbcommon, freetype, PAM, libsystemd y una fuente
monoespaciada. Para el terminal integrado también se necesita libtsm 4.6.0,
compilada desde el código fuente (ver más abajo).

Paquetes de desarrollo según la distribución:

| Componente | Fedora / RHEL / Rocky | Debian / Ubuntu | Arch |
|------------|-----------------------|-----------------|------|
| toolchain | `gcc-c++ cmake make` | `g++ cmake make` | `base-devel cmake` |
| pkg-config | `pkgconf-pkg-config` | `pkg-config` | `pkgconf` |
| libdrm | `libdrm-devel` | `libdrm-dev` | `libdrm` |
| libinput | `libinput-devel` | `libinput-dev` | `libinput` |
| libudev | `systemd-devel` | `libudev-dev` | `systemd-libs` |
| freetype | `freetype-devel` | `libfreetype-dev` | `freetype2` |
| xkbcommon | `libxkbcommon-devel` | `libxkbcommon-dev` | `libxkbcommon` |
| libsystemd | `systemd-devel` | `libsystemd-dev` | `systemd-libs` |
| PAM | `pam-devel` | `libpam0g-dev` | `pam` |
| fuente mono | `dejavu-sans-mono-fonts` | `fonts-dejavu-core` | `ttf-dejavu` |
| compilar libtsm | `meson ninja-build git` | `meson ninja-build git` | `meson ninja git` |

En Rocky y RHEL 9, `libinput-devel` y `ninja-build` están en el repositorio CRB, que
viene desactivado. Agrega `--enablerepo=crb` al `dnf install`, o actívalo de forma
permanente con `sudo dnf config-manager --set-enabled crb`.

## La biblioteca del terminal (libtsm)

El terminal se dibuja con libtsm. Fedora incluye la versión 4.4.2, que tiene un
desbordamiento de heap al redimensionar, y otras distribuciones no la incluyen, por
lo que fbtop compila su propia versión 4.6.0 en /usr/local. Basta con ejecutarlo una
vez por máquina:

```sh
packaging/build-libtsm.sh
```

libtsm 4.6.0 requiere meson 1.1 o superior, que ya viene en Fedora, Arch, Debian 13
y Ubuntu 24.04. En versiones más antiguas hay que actualizar meson primero:

- Debian 12: activa bookworm-backports y luego `sudo apt install -t bookworm-backports meson`.
- Rocky 9, Ubuntu 22.04 y otras: instala meson y ninja en un venv y agrega
  `~/meson/bin` a tu PATH:

  ```sh
  python3 -m venv ~/meson && ~/meson/bin/pip install 'meson<1.12' ninja
  ```

  (En Debian y Ubuntu, `python3 -m venv` requiere el paquete `python3-venv`.) El
  límite `<1.12` se debe a Rocky 9, que trae Python 3.9, y meson 1.12 en adelante
  requiere 3.10. Se usa un venv porque Debian 12 y los Ubuntu recientes no permiten
  un `pip install meson` directamente sobre el Python del sistema.

Ejecuta el script con tu usuario normal: compila sin privilegios y solo usa sudo
para instalar.

Si libtsm no está disponible al configurar fbtop, la compilación funciona de todos
modos, pero sin el terminal.

## Compilar e instalar

```sh
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
sudo sh packaging/install.sh
sudo systemctl enable --now fbtop
```

Por defecto, `install.sh` copia el binario a /usr/local/bin (se puede cambiar con
`PREFIX`), instala la unidad de systemd, genera el archivo PAM según la pila de
autenticación de tu distribución y crea /etc/fbtop (se puede cambiar con
`CONFIG_DIR`). La unidad usa tty8, y `systemctl enable` hace que fbtop se inicie con
el sistema. Para usar otra consola, cambia el número en los tres lugares donde
aparece en /etc/systemd/system/fbtop.service (`--vt` en ExecStart,
`Conflicts=getty@tty8.service` y `TTYPath=/dev/tty8`) y luego ejecuta
`sudo systemctl daemon-reload`.

Para probarlo sin instalarlo como servicio, ejecuta `sudo build/fbtop` desde una
consola de texto. Con `--seconds N` se cierra solo después de N segundos. Otras
opciones: `--card /dev/dri/cardN` cuando la pantalla no está en card0 (varias GPU, o
un adaptador de BMC junto a una tarjeta dedicada), `--font /ruta/a/mono.ttf` para
usar otra fuente monoespaciada, `--config DIR` y `--vt N`. Solo un fbtop puede
ocupar una consola: si el servicio ya está corriendo en tty8, una ejecución manual en
esa consola no va a iniciar, así que detén el servicio o usa `--vt 9`.

Un `kill` normal (SIGTERM) desde otra consola o por ssh cierra fbtop limpiamente. Lo
mismo pasa con Ctrl+C en la consola desde donde lo lanzaste, después de volver a
ella con Ctrl+Alt+Fn (en la consola de fbtop, el teclado solo le llega a fbtop y
ninguna tecla lo cierra). Si una ejecución manual se cae o se mata con SIGKILL
(`kill -9`), no alcanza a restaurar su consola: tty8 queda en modo gráfico con el
teclado desactivado, y Ctrl+Alt+Fn no funciona ahí. Desde una sesión ssh,
`sudo chvt 1` cambia a otra consola (Alt+SysRq+R también recupera el teclado, si
`kernel.sysrq` lo permite), y la próxima vez que fbtop se ejecute en esa consola
dejará el teclado funcionando al salir. El servicio no tiene este problema, porque
systemd restablece la consola cada vez que fbtop se detiene.

## Cómo funciona la configuración

La configuración está en /etc/fbtop:

```
/etc/fbtop/
  fbtop.toml        ajustes globales
  widgets/          un archivo .toml por widget
    cpu.toml
    mem.toml
    ...
```

Si todavía no existe un fbtop.toml, fbtop crea uno por defecto junto con dos widgets
iniciales (cpu y mem), para que una máquina nueva muestre algo desde el principio.
Los widgets iniciales solo se crean si esos archivos no existen, por lo que borrar
fbtop.toml para regenerarlo no reinicia tu disposición.

A partir de ahí, cada archivo .toml en widgets/ es un widget: si agregas un archivo,
el widget aparece, y si lo borras, desaparece (los cambios se aplican con
`systemctl reload fbtop`; ver Ejecutar como servicio). No hay una lista central.
Puedes tener varios widgets del mismo tipo, cada uno en su propio archivo con su
título, filtros y posición. Cuando mueves un widget con el mouse, fbtop guarda la
nueva posición en el bloque [grid] de ese archivo sin tocar el resto.

## Ajustes globales: fbtop.toml

```toml
[general]
refresh_ms = 1000            # intervalo de muestreo y redibujo; más alto usa menos CPU
watermark = ""               # etiqueta de esquina: "" para ninguna, "hostname" para este host, o cualquier texto
watermark_pos = "bottom-right"   # {top,bottom}-{left,right,center}

[grid]
cell = 64                    # tamaño objetivo de celda en píxeles (se redondea para llenar la pantalla)

[security]
user = "auto"               # cuenta con la que autenticar (ver SECURITY.es.md)
relock_seconds = 120        # el desbloqueo dura estos segundos y luego vuelve a bloquear

[input]
layout = "us"               # distribución de teclado xkb
cursor_hide_seconds = 8     # ocultar el puntero tras N segundos inactivo (0 = nunca)

[display]
mode = ""                   # "" usa la resolución preferida del monitor; indica una
                            # concreta como "1440x900" (o "1440x900@60") para
                            # fijarla
```

refresh_ms es el ajuste que más influye en el uso de CPU. Subirlo a 2000 o más
reduce el consumo de recursos.

Usa `[display].mode` para fijar la resolución cuando la consola arranca con una
equivocada. Algunas GPU de servidor y los KVM remotos como iLO ofrecen un modo de
respaldo más bajo si la pantalla no está lista cuando fbtop se inicia, lo que achica
la grilla y comprime la disposición. `mode = "1440x900"` fuerza ese modo cuando el
conector lo ofrece y, si no lo ofrece, usa el modo preferido. En ese caso el log
muestra los modos disponibles, y basta con reiniciar fbtop con la pantalla ya lista
para que tome el modo fijado.

## Widgets

Cada archivo de widget tiene un type, un title opcional y un bloque [grid]. La
posición se indica en celdas de la grilla: x,y es la celda superior izquierda y w,h
el tamaño.

```toml
type = "cpu"
title = "PROCESADOR"    # opcional, reemplaza el título por defecto del panel

[grid]
x = 0
y = 0
w = 7
h = 4
# z = 2                 # orden de apilado para widgets superpuestos
```

| Tipo | Muestra |
|------|---------|
| `cpu` | Porcentaje de uso de CPU e historial |
| `mem` | Uso de memoria |
| `disks` | Uso y actividad de E/S por sistema de archivos |
| `net` | Tasa de transferencia por interfaz |
| `top` | Los procesos que más consumen, con botones de señal (bloqueados) |
| `sensors` | Temperaturas desde /sys/class/hwmon |
| `exec` | La salida de un comando (ver más abajo) |
| `terminal` | Una shell integrada (ver más abajo) |

## Filtros

top, disks, net y sensors aceptan listas de inclusión y de exclusión. Los nombres se
comparan como patrones glob (fnmatch): un nombre sin comodines debe coincidir
exactamente, y `*` y `?` funcionan como comodines, así que `*worker*` busca una
subcadena y `python*` un prefijo.

```toml
[top]
hide_kernel = true              # omitir [kworker] y similares; activo por defecto
only = ["nginx", "postgres*"]   # mostrar solo estos
# hide = ["chronyd", "*worker*"]

[disks]
# mounts = ["/", "/var"]
# hide   = ["/boot/efi"]

[net]
# interfaces = ["eth0"]         # lo se omite siempre
# hide       = ["docker0", "virbr0"]

[sensors]
max_c = 100                     # máximo del gráfico en Celsius
interval_ms = 3000
# show = ["Package id 0"]
# hide = ["tg3 #3"]
```

Una lista de inclusión (only, mounts, interfaces, show) limita lo que se muestra; si
la omites, se muestra todo. Una lista de exclusión (hide) se aplica después. Con las
dos se pueden armar widgets dedicados, por ejemplo un net para una sola interfaz o
un top que vigile un solo servicio.

## Plugins exec

El widget exec ejecuta un comando de shell en un hilo aparte y muestra su salida. El
comando tiene un tiempo límite estricto y, si lo supera, se mata todo su grupo de
procesos, así que nunca puede trabar el dibujo de la pantalla. Es la forma de
agregar datos que fbtop no recopila por sí mismo, en el lenguaje que quieras.

Hay dos formatos de salida, y fbtop detecta cuál se usa.

Un número por línea: la primera línea es el valor y una segunda línea opcional es la
etiqueta.

```toml
type = "exec"
[exec]
cmd = "awk -v n=$(nproc) '{p=$1/n*100; printf \"%.0f\\n%.2f load (1m)\\n\", p, $1}' /proc/loadavg"
interval_ms = 2000
title = "CARGA"
render = "graph"        # graph, bar, vu o digital
[grid]
x = 0
y = 9
w = 7
h = 4
```

Un objeto JSON plano, `{value, text, state}`: value alimenta la barra y el
historial, text es el texto que se muestra, y state (good, warn o danger) define el
color directamente.

```toml
type = "exec"
[exec]
cmd = "df --output=pcent / | awk 'NR==2{gsub(/%/,\"\",$1); s=($1>90?\"danger\":$1>75?\"warn\":\"good\"); printf \"{\\\"value\\\": %d, \\\"text\\\": \\\"%d%% /\\\", \\\"state\\\": \\\"%s\\\"}\", $1, $1, s}'"
interval_ms = 5000
title = "RAÍZ"
render = "bar"
```

Para consultar un endpoint HTTP no se necesita nada especial: basta con usar curl (y
jq para APIs JSON) en el comando. Hay un ejemplo en packaging/examples/exec-http.toml.
La opción render define la apariencia: graph (minigráfico), bar (barra), vu
(vúmetro) o digital (número grande).

Los plugins exec tienen implicancias de seguridad; ver SECURITY.es.md.

## El widget de terminal

Una shell real sobre un PTY, dibujada como una grilla de caracteres. Requiere que
libtsm esté disponible al compilar.

```toml
type = "terminal"
[terminal]
shell = "/bin/bash"
# command = "top -d 2"   # ejecutar un comando fijo en vez de la shell configurada
font_px = 14
scrollback = 2000
# hint = false           # ocultar la etiqueta "clic para enfocar"
[grid]
x = 0
y = 4
w = 15
h = 8
```

El terminal siempre se puede ver, incluso con el panel bloqueado. Para enfocarlo y
escribir en él se necesita el mismo desbloqueo PAM que para los botones de señal.
Con command puedes dejar algo como top corriendo sin autenticación, ya que eso solo
permite mirar. F12 quita el foco. Para recorrer el historial usa Shift+RePág y
Shift+AvPág. La shell sigue viva cuando el panel se vuelve a bloquear, y se reinicia
si termina. Cuando termina, todo lo que se lanzó desde ella termina también,
incluidos los trabajos en segundo plano y los lanzados con nohup; si necesitas que
un trabajo largo siga corriendo, lánzalo con systemd o tmux. Si fbtop se cae o se
mata con SIGKILL, systemd detiene todo lo que quede en el servicio, y solo sigue
corriendo un trabajo lanzado con systemd-run. En una ejecución manual no hay esa
limpieza: la shell solo recibe el cuelgue (SIGHUP) del kernel, y un trabajo lanzado
con nohup sigue corriendo.

## Teclado y mouse

- Con la disposición desbloqueada: arrastra el cuerpo de un widget para moverlo (se
  ajusta a las celdas), arrastra su borde derecho o inferior para cambiar su tamaño,
  o haz clic en un widget para traerlo al frente. Si arrastras con todo bloqueado,
  primero se te pide la contraseña. Haz clic en cualquier proceso del widget `top`
  para abrir su menú de señales.
- F2 cambia a tty2, donde aparece la consola de login de tu sistema si hay un getty
  configurado ahí; Ctrl+Alt+F8 vuelve a fbtop. Ctrl+Alt+F1 a F12 cambian de consola
  como siempre.
- F12 quita el foco del terminal.
- fbtop no se cierra con ninguna tecla, porque un servicio no debería caerse por un
  Esc presionado sin querer. Para detenerlo, usa `systemctl stop fbtop`.

## Ejecutar como servicio

install.sh instala fbtop.service, que ocupa tty8 (Conflicts=getty@tty8) y se
reinicia si falla (Restart=always). Al reiniciarse, fbtop vuelve a inicializar la
pantalla y la redibuja, así que se recupera solo después de una caída o un reinicio.
Adminístralo con `systemctl status|restart|stop fbtop` y revisa su registro con
`journalctl -u fbtop`.

Si no hay una pantalla conectada, o widgets/ no tiene ningún archivo .toml, fbtop
espera sin ocupar la consola y vuelve a revisar cada 10 segundos, así que un
servidor que arranca con el monitor desconectado no se ve afectado hasta que se
conecta uno. El journal indica qué está esperando.

Después de editar la configuración o los archivos de widgets, aplica los cambios con
`systemctl reload fbtop` (envía SIGHUP). fbtop vuelve a leer los archivos de widgets
y reconstruye la disposición sin reiniciarse. Un terminal abierto conserva su sesión
si solo cambian su posición, comentarios o formato; cualquier otro cambio en su
configuración abre una sesión nueva y cierra la anterior junto con sus trabajos.
Algunos ajustes solo se leen al iniciar y necesitan un `restart` completo: la
resolución de pantalla (`[display].mode`), `refresh_ms`, la distribución de teclado,
`cursor_hide_seconds` y la fuente. Un reload también vuelve a bloquear el panel. Si
fbtop.toml no se puede leer, el reload se omite y fbtop sigue con la última
configuración válida.
