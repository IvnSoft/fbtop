# fbtop

Un panel de monitoreo para la consola de servidores Linux. Dibuja directamente en la
pantalla a través de DRM/KMS, la misma interfaz que usa el kernel para manejar la
pantalla, por lo que no necesita servidor X ni Wayland. Conecta un monitor a un
servidor sin escritorio y, en lugar de un prompt de login, verás gráficos.

![fbtop corriendo en la consola de un servidor](docs/screenshot.png)

Los servidores de rack suelen tener un puerto VGA y una GPU integrada básica (la
Matrox G200 es muy común) en la que nadie instala un escritorio. Las opciones
quedan en una consola de texto o en instalar una pila gráfica completa que
preferirías no tener en esa máquina. fbtop es el punto intermedio: ocupa una
terminal virtual y muestra una grilla de widgets con CPU, memoria, discos, red,
temperaturas, los procesos que más consumen, métricas propias generadas por tus
scripts y un terminal real en el que puedes escribir. Es un solo binario pequeño
que usa alrededor de 15 MB de RAM en uso normal, así que no interfiere con lo que
el servidor tiene que hacer. Lleva funcionando todos los días desde agosto de 2026
en los servidores de mi propio datacenter y de mi homelab.

## Compilar

Se recomienda compilar fbtop en la misma máquina donde se va a ejecutar. Un binario
compilado en otro equipo solo funciona si ese equipo tiene una glibc y versiones de
bibliotecas compatibles.

Necesitas CMake 3.20 o superior y un compilador C++20; GCC 11 es suficiente.

En Fedora, las dependencias se instalan con:

```sh
sudo dnf install gcc-c++ cmake pkgconf-pkg-config libdrm-devel libinput-devel \
  systemd-devel freetype-devel libxkbcommon-devel pam-devel \
  dejavu-sans-mono-fonts meson ninja-build git
```

Los nombres de los paquetes para Debian, Ubuntu, Arch y Rocky/RHEL están en la
[guía de instalación](INSTALL.es.md).

El terminal integrado necesita libtsm 4.6.0. Fedora incluye la versión 4.4.2, que
tiene un desbordamiento de heap al redimensionar, y otras distribuciones no incluyen
libtsm, por lo que fbtop compila su propia copia en /usr/local. Basta con ejecutar
esto una vez por máquina:

```sh
packaging/build-libtsm.sh
```

Luego compila:

```sh
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

E instálalo como servicio de systemd:

```sh
sudo sh packaging/install.sh
sudo systemctl enable --now fbtop
```

En la guía de instalación se explica cómo elegir la consola donde se ejecuta y cómo
lanzarlo manualmente para probarlo.

## Widgets y disposición

Cada panel en pantalla es un widget. Cambiar la disposición modifica archivos en la
máquina, por lo que requiere el mismo desbloqueo que las demás acciones (ver
Seguridad más abajo). Al arrastrar un widget se te pide la contraseña; una vez
desbloqueado, puedes arrastrarlo para moverlo (se ajusta a la grilla) o arrastrar su
borde derecho o inferior para cambiar su tamaño, y la nueva disposición se guarda
automáticamente. Puedes tener varios widgets del mismo tipo, cada uno con su propia
configuración.

Los widgets incluidos son `cpu`, `mem`, `disks`, `net`, `top` (la lista de procesos,
con botones para enviar señales), `sensors` (temperaturas desde hwmon), `exec`
(ejecuta un comando tuyo) y `terminal` (una shell integrada).

## Configuración

La configuración está en /etc/fbtop: un archivo global y un archivo por widget
dentro de `widgets/`. Para agregar un widget, crea un archivo `.toml` en ese
directorio; para quitarlo, borra el archivo. No hay una lista central que editar. En
`packaging/examples/` hay archivos de ejemplo para la mayoría de los tipos de widget
y tres plugins exec; cpu y mem solo necesitan su posición.

El widget `exec` es la forma de agregar datos que fbtop no recopila por sí mismo.
Configúralo con cualquier comando que imprima un número o un objeto JSON pequeño, y
fbtop graficará esa salida. El comando puede estar escrito en cualquier lenguaje. El
directorio de ejemplos incluye un lector de carga del sistema (load average), un
chequeo HTTP y una fuente JSON para empezar.

## Seguridad

fbtop parte de la base de que quien está frente a la consola puede mirar, pero no
necesariamente actuar. Ver el panel no tiene restricciones. Todo lo que modifica la
máquina queda bloqueado hasta que te autentiques con la contraseña de tu cuenta a
través de PAM: enviar una señal desde la lista de procesos, escribir en el terminal
y reorganizar la disposición. El desbloqueo dura un tiempo fijo (`relock_seconds`) y
luego se cierra solo; también se cierra al cambiar a otra consola. Cada desbloqueo,
cada señal y cada uso de un desbloqueo activo (enfocar el terminal, guardar la
disposición) quedan registrados en el journal de systemd.

Si este modelo no se ajusta a lo que necesitas, puedes relajarlo o eliminarlo. El
bloqueo se puede desactivar, y el widget de terminal se puede dejar fuera de la
configuración por completo. [SECURITY.es.md](SECURITY.es.md) explica cómo hacerlo, y
qué está protegido y qué no.

## Desarrollo

fbtop se desarrolló en conjunto con Claude, de Anthropic, que trabajó conmigo en el
código, las revisiones y la documentación.

## Licencia

Apache-2.0. Ver [LICENSE](LICENSE).
