# Seguridad

fbtop está pensado para una pantalla que otras personas pueden ver, pero no
necesariamente controlar. Esta página explica cómo funciona el bloqueo, cómo
cambiarlo y qué conviene saber antes de agregar un plugin exec.

## El bloqueo: mirar no es lo mismo que actuar

Ver el panel nunca tiene restricciones. Todo lo que modifica la máquina está detrás
de un único bloqueo:

- enviar una señal desde el widget `top` (por ejemplo, para matar un proceso),
- enfocar el widget `terminal` y escribir en él,
- mover, redimensionar o traer al frente un widget, ya que la disposición se guarda
  en archivos de root.

Mientras el panel está bloqueado, todo esto se ve pero no responde. Para actuar, hay
que desbloquearlo con la contraseña de una cuenta real, que PAM verifica. El
desbloqueo dura un tiempo fijo y luego se cierra solo. Enviar una señal o enfocar el
terminal reinicia ese plazo, pero escribir no. También se cierra al cambiar a otra
consola. Cada desbloqueo, cada señal, cada vez que se enfoca el terminal, cada
renovación del plazo y cada vez que se guarda la disposición quedan registrados en
el journal de systemd junto con la cuenta que desbloqueó, de modo que
`journalctl -u fbtop` muestra cuándo se abrió el bloqueo y qué se hizo mientras
estuvo abierto. Lo que se escribe en el terminal no se registra.

El bloqueo se controla con dos ajustes en fbtop.toml:

```toml
[security]
user = "auto"          # "auto" acepta la contraseña de $SUDO_USER o la de root si
                       # $SUDO_USER está definido (por ejemplo, al ejecutar fbtop
                       # manualmente con sudo), y si no, solo la de root; bajo el
                       # servicio de systemd no hay $SUDO_USER, así que autentica
                       # como root. También se puede indicar una cuenta fija, como "root".
relock_seconds = 120   # el desbloqueo dura estos segundos
```

En Ubuntu, y en Debian cuando no se le asignó contraseña a root durante la
instalación, la cuenta root está bloqueada, por lo que con el valor por defecto el
servicio no puede desbloquear nada. Indica en `user` una cuenta que tenga contraseña
(idealmente una que exista solo para desbloquear fbtop, por los motivos que se
explican más abajo), o asígnale una contraseña a root. fbtop nunca envía una
contraseña vacía, así que una cuenta sin contraseña tampoco puede desbloquearlo.

La autenticación pasa por /etc/pam.d/fbtop, que install.sh genera según tu
distribución: incluye system-auth en Fedora, RHEL, Rocky y Arch, o common-auth y
common-account en Debian y Ubuntu. Como reutiliza la pila de autenticación del
sistema, hereda todo lo que esa pila ya exige. Revisa qué incluye antes de confiar
en ella: pam_faillock, donde está activado, bloquea una cuenta después de varios
intentos fallidos (con su configuración por defecto, tres intentos en 15 minutos la
bloquean por 10 minutos), pero por defecto no bloquea a root, que es la cuenta con
la que desbloquea el servicio.

Para una cuenta que no es root, esa protección se vuelve en tu contra. Un desbloqueo
fallido cuenta como intento fallido para cada cuenta que fbtop probó. Si ejecutas
fbtop manualmente con sudo (en ese caso también prueba $SUDO_USER) o indicas una
cuenta concreta en `user`, cualquiera frente a la pantalla puede dejar esa cuenta sin
acceso por ssh ni sudo con un par de contraseñas incorrectas, y mantenerla bloqueada
con nuevos intentos. fbtop no impone ningún límite propio aparte del de PAM. En una
pantalla a la que tienen acceso otras personas, ejecútalo como servicio con
`user = "auto"` (así solo prueba root), o usa una cuenta que exista solo para
desbloquear fbtop.

fbtop solo respeta los ajustes de `[security]` si tanto fbtop.toml como /etc/fbtop
pertenecen a root (o a la cuenta del servicio) y nadie más puede escribir en ellos.
Si alguno de los dos es escribible por otro usuario, fbtop ignora toda la sección
`[security]` y usa los valores por defecto, para que nadie pueda editar la
configuración y apuntar el desbloqueo a una cuenta que controla.

## Modo de solo lectura

Para poner fbtop en una pantalla mural donde nadie deba poder actuar, haz que el
desbloqueo sea imposible. Reemplaza /etc/pam.d/fbtop por una pila que siempre
rechace:

```
auth     required  pam_deny.so
account  required  pam_deny.so
```

Así ninguna contraseña desbloquea el panel. La lista de procesos y cualquier widget
de terminal siguen visibles, pero no se pueden usar para modificar nada. Si no
quieres una shell en pantalla, deja también fuera el widget de terminal (ver la
sección siguiente).

Si por el contrario quieres que el desbloqueo funcione siempre (la solicitud de
contraseña sigue apareciendo, pero PAM acepta cualquier cosa, lo que solo tiene
sentido en una máquina cuyo acceso físico controlas), usa pam_permit:

```
auth     required  pam_permit.so
account  required  pam_permit.so
```

install.sh vuelve a generar este archivo, así que aplica tu cambio de nuevo después
de reinstalar, o guarda tu propia copia.

## Quitar el acceso al terminal

El widget de terminal se puede quitar de dos maneras:

- Dejarlo fuera de la configuración. Si ningún archivo de widget tiene
  `type = "terminal"`, no hay shell en pantalla. Es la opción simple, y se aplica
  por máquina.
- Compilar sin libtsm. Si libtsm no está disponible al configurar la compilación,
  fbtop se compila sin soporte de terminal, y el widget no se puede agregar ni
  siquiera editando la configuración. Usa esta opción cuando quieras que la
  funcionalidad no exista en el binario.

En ambos casos, los botones de señal de la lista de procesos siguen disponibles
(detrás del bloqueo), a menos que además configures el bloqueo para que siempre
rechace, como se explica más arriba.

Lo que lances desde el terminal del panel no sigue corriendo cuando este se cierra.
Cuando la shell termina, cuando el servicio se detiene o cuando un reload reconstruye
el terminal porque cambió su configuración, fbtop envía SIGHUP a todos los procesos
de la sesión de la shell y luego mata los que queden, para que ningún trabajo
ejecutado como root siga corriendo sin que nadie lo note. Un proceso que abrió su
propia sesión (por ejemplo, con setsid) se salva de esa limpieza, pero no de
systemd: cuando fbtop se detiene, se cae o se mata con SIGKILL, systemd termina
todos los procesos que queden en el servicio, y solo sigue corriendo un trabajo
lanzado con systemd-run, que systemd ejecuta como una unidad aparte. En una
ejecución manual no hay esa limpieza: si fbtop se cae o se mata con SIGKILL, la
shell solo recibe el SIGHUP del kernel y un trabajo lanzado con nohup sigue
corriendo, así que revisa `ps` después.

## Los plugins exec ejecutan comandos

Un widget exec ejecuta un comando de shell, así que trata su configuración como
código.

- Por defecto, los comandos se ejecutan como root (la cuenta con la que corre el
  servicio), y por eso funcionan plugins como `smartctl`. El entorno se reduce a un
  PATH mínimo; las variables de entorno del daemon no se heredan.
- Puedes reducir los privilegios de cada widget con `user`:

  ```toml
  [exec]
  cmd  = "..."
  user = "nobody"
  ```

  Si el usuario no existe, el plugin no se inicia (falla de forma segura).
- Si un usuario sin privilegios pudiera escribir el archivo de un widget, podría
  ejecutar código como root. Para evitarlo, fbtop se niega a cargar un widget exec o
  terminal a menos que tanto el archivo .toml como el directorio que lo contiene
  pertenezcan a root (o a la cuenta del servicio) y no tengan permiso de escritura
  para el grupo ni para otros usuarios. Se revisa también el directorio porque, si
  es escribible, basta para crear un widget nuevo. Cada widget omitido queda
  registrado en el journal. Mantén /etc/fbtop y su directorio widgets como
  propiedad de root con permisos 755, y los archivos con permisos 644.
- Un plugin no puede seguir corriendo después de su tiempo límite, ni siquiera si
  cierra stdout y se queda vivo: al cumplirse el plazo se mata todo su grupo de
  procesos, y esa ejecución no muestra ningún valor. Cuando un plugin termina de
  forma normal, también se mata lo que haya dejado corriendo en su grupo de
  procesos (un trabajo enviado al fondo con `&`). Una parte del plugin que abra a
  propósito su propia sesión o grupo (con setsid, o una herramienta que se
  convierte sola en daemon) sigue corriendo hasta que se detiene el servicio, así
  que mantén simples los comandos de los plugins.
- La entrada estándar y la salida de errores de un plugin van a /dev/null, y el
  plugin no tiene terminal de control, así que no hereda la consola desde donde se
  lanzó fbtop. Aun así, un plugin que corre como root puede abrir cualquier consola
  por su ruta, otra razón más para usar `user`.
- Cuando hay que matar un plugin, el journal lo identifica por el título de su
  widget, nunca por su comando. Aun así, no pongas secretos en `cmd`: mientras se
  ejecuta, cualquier usuario local puede ver su línea de comandos con `ps`.

## Qué se registra

Cada intento de desbloqueo con su resultado, y cada señal enviada, se registran en
el journal mediante sd_journal_send. También cada uso de un desbloqueo activo:
enfocar el terminal, una acción que renueva el plazo y cada vez que se guarda la
disposición, siempre con la cuenta que desbloqueó. Todos estos registros comparten
el mismo MESSAGE_ID y se distinguen por FBTOP_ACTION (`terminal-focus`,
`lease-refresh`, `layout-save`). Ver el panel no se registra, porque no modifica
nada, y tampoco lo que se escribe en el terminal.

## Lo que fbtop no protege

fbtop protege su propia interfaz, no la máquina. Alguien con acceso físico puede
presionar F2 para cambiar a tty2; si tu sistema tiene un getty ahí, como la mayoría,
verá un prompt de login normal, protegido por el login del sistema y no por fbtop.
fbtop desactiva el manejo de teclado del kernel en su propia consola, así que
Ctrl+Alt+Supr en una pantalla de fbtop bloqueada no reinicia la máquina, y la
consola de fondo nunca recibe lo que se escribe ahí. Eso solo aplica a la consola
de fbtop: F2 o Ctrl+Alt+F1 a F12 llevan a una consola normal, donde Ctrl+Alt+Supr
reinicia como siempre. Para desactivarlo en toda la máquina, ejecuta
`systemctl mask ctrl-alt-del.target` y además agrega `CtrlAltDelBurstAction=none`
bajo `[Manager]` en un archivo dentro de /etc/systemd/system.conf.d/, porque
presionarlo más de siete veces en dos segundos fuerza un reinicio aunque el target
esté enmascarado. Mientras estás en otra consola, fbtop ignora por completo el
teclado y el mouse.

Algunas teclas ni siquiera pasan por una consola. systemd-logind lee las teclas de
encendido, suspensión e hibernación directamente del teclado, sin importar qué
consola esté en primer plano, y por defecto la tecla de encendido apaga la máquina.
En una pantalla a la que tienen acceso otras personas, configura
`HandlePowerKey=ignore`, `HandleSuspendKey=ignore` y `HandleHibernateKey=ignore`
(los demás ajustes `Handle*Key` están en logind.conf(5)) en un archivo dentro de
/etc/systemd/logind.conf.d/. El cambio se aplica cuando logind se reinicia o, a más
tardar, en el próximo arranque. La tecla Magic SysRq es un caso aparte: el kernel la
procesa por debajo de cualquier consola, así que su funcionamiento depende del
ajuste `kernel.sysrq` (0 la desactiva).

El cifrado de disco, las contraseñas de BIOS o firmware y la seguridad física son
temas aparte. El bloqueo existe para que alguien que pasa por ahí no pueda matar un
proceso ni escribir un comando en un panel que dejaste en una pantalla, no para
reemplazar el control de quién tiene acceso al hardware.
