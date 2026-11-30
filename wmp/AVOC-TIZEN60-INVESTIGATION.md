# AVOC — referencia consolidada para Moonlight Tizen

Este documento sustituye las notas incrementales anteriores. Reúne las interfaces AVOC relevantes, separa las API destinadas a HDMI de las destinadas al reproductor interno de Tizen y distingue las firmas C de los contratos D-Bus.

## 1. Conclusiones operativas para Moonlight

Moonlight utiliza el reproductor interno de Tizen (UNIPLAYER). Para este caso, la interfaz apropiada es **Cloud Game Mode**:

- Activar con `avoc_set_cloud_game_mode(1)` al iniciar correctamente el stream.
- Consultar el estado con `avoc_get_cloud_game_mode(&onoff)`.
- Desactivar con `avoc_set_cloud_game_mode(0)` al terminar y liberar el reproductor.
- El supervisor de WMP también debe desactivarlo si el proceso termina inesperadamente.

Las funciones ordinarias `avoc_set_game_mode`, `avoc_get_game_mode` y `avoc_check_game_mode` corresponden al control de Game Mode de fuentes externas HDMI. **No se deben utilizar para gestionar el stream interno de Moonlight.** Tampoco aportan una comprobación útil de las capacidades del hardware de pantalla que Moonlight necesita para su propio stream: esa comprobación pertenece al escenario de una fuente HDMI externa.

`avoc_get_low_input_lag_status` es una consulta de diagnóstico AVE independiente. Puede utilizarse en compilaciones de debug para registrar el nivel de baja latencia informado por AVE, pero no sustituye al getter de Cloud Game Mode.

## 2. Arquitectura y distinción de interfaces

Servicio D-Bus:

- Bus name: `org.tizen.tv.avoc`
- Object path: `/org/tizen/tv/avoc`
- Interface: `org.tizen.tv.avoc.AvOutputControl`

Hay tres niveles distintos:

1. **API C pública de `libavoc.so`**: funciones exportadas que Moonlight resuelve con `dlsym`.
2. **Proxy D-Bus**: serializa los argumentos C y realiza la llamada al servicio.
3. **Métodos D-Bus de `avocd`**: contratos de entrada y salida de los métodos del servicio.

No se deben confundir los parámetros de una función C con los campos de la tupla D-Bus. En particular, los getters C utilizan un puntero de salida y devuelven por separado el código de retorno de la llamada.

## 3. Cloud Game Mode — API principal para Moonlight

### 3.1 Firmas C confirmadas en `libavoc.so`

```c
int avoc_set_cloud_game_mode(int onoff);
int avoc_get_cloud_game_mode(int *onoff);
```

- `avoc_set_cloud_game_mode(1)`: solicita activar Cloud Game Mode.
- `avoc_set_cloud_game_mode(0)`: solicita desactivarlo.
- `avoc_get_cloud_game_mode(&onoff)`: escribe el estado en `onoff` (1 activado, 0 desactivado) y devuelve por separado el código C de la llamada.
- El valor escrito a través de `onoff` no es el retorno C.
- Los wrappers nativos y sus helpers proxy están exportados en la librería examinada.

### 3.2 Contratos D-Bus confirmados

| Método | Entrada | Salida | Significado |
|---|---|---|---|
| `SetCloudGameMode` | `(i)` | `(i)` | Recibe `onoff`; devuelve `return_value` |
| `GetCloudGameMode` | `()` | `(ii)` | Devuelve `(onoff, return_value)` |

El orden de la respuesta de `GetCloudGameMode` es importante: primer entero, estado; segundo entero, resultado del método.

### 3.3 Comportamiento del daemon

En el `avocd` examinado:

- `on_set_cloud_game_mode` escribe el valor recibido en el ajuste AVOC `0x13A`, emite el evento `0x1B) y completa la llamada con resultado `0`.
- `on_get_cloud_game_mode` lee el ajuste `0x13A` y devuelve `(onoff, 0)`.
- El helper interno `avocd_get_cloud_game_mode(AvocData*, int*)` escribe el valor leído a través del puntero y devuelve C `0`.

El getter confirma el estado Cloud Game Mode registrado por AVOC. No es, por sí solo, una medición de latencia ni una lectura directa del resultado físico del procesamiento AVE/DRM.

### 3.4 Relación con el pipeline AVE/DRM

El daemon contiene rutas específicas para el procesamiento de Cloud Game:

| Función del daemon | Responsabilidad observada |
|---|---|
| `avocd_ave_set_cloud_game_info(int onoff, int mode)` | Llama a `ave_api_set_cloud_game_info` |
| `avocd_secvideo_set_cloud_game_inputlag_mode(avoc_cloud_game_inputlag_e)` | Traduce el modo y llama a `secvideo_drm_set_input_lag_mode` |
| `avocd_get_low_input_lag_mode(...)` | Obtiene la preferencia de baja latencia según fuente/modo |
| `avocd_set_low_input_lag_mode(...)` | Aplica la lógica de baja latencia según fuente/modo |

El mensaje de depuración de la ruta AVE identifica el segundo argumento de `avocd_ave_set_cloud_game_info`:

- `mode = 0`: input-lag mode.
- `mode = 1`: picture-quality mode.

Este selector no es el argumento `onoff` de Cloud Game Mode ni el enum que traduce el wrapper DRM.

El handler D-Bus de `SetCloudGameMode` almacena el ajuste y emite el evento de cambio. El daemon contiene las rutas AVE/DRM que gestionan el procesamiento de vídeo; no se debe confundir el retorno satisfactorio del método D-Bus con una medición física de latencia.

## 4. AVE Low Input Lag Status — diagnóstico

### 4.1 Firma C confirmada

```c
int avoc_get_low_input_lag_status(int *status);
```

El wrapper C recibe un puntero de salida. Escribe el estado AVE a través de `status` y devuelve por separado el código de retorno C.

No se ha encontrado un setter C exportado equivalente en la `libavoc.so` examinada. Moonlight consulta este estado; no lo modifica directamente mediante una función `avoc_set_low_input_lag_status`.

### 4.2 Contrato D-Bus y estados AVE

| Método | Entrada | Salida |
|---|---|---|
| `GetLowInputLagStatus` | `()` | `(ii)`: `(status, return_value)` |

La interpretación funcional de los estados AVE es:

| `status` | Estado |
|---:|---|
| 0 | Normal / baja latencia desactivada |
| 1 | Baja latencia estándar |
| 2 | Baja latencia máxima / ultra baja latencia (FAST) |

El segundo entero D-Bus es el resultado de la llamada, independiente del estado. En C, el wrapper entrega el estado mediante `int *status` y el resultado mediante el `int` de retorno.

### 4.3 Uso en Moonlight

Esta consulta es de diagnóstico. En compilaciones `MLT_TRACE`:

- Consultar después de activar o desactivar Cloud Game Mode.
- Comprobar primero el retorno C.
- Si la consulta falla, registrar el código de error y no interpretar el contenido del puntero como un estado válido.
- Si tiene éxito, registrar el valor y su etiqueta (Normal, Low latency o Ultra-low latency).

El estado Low Input Lag es una lectura separada de Cloud Game Mode. Registrar ambos permite observar el ajuste Cloud solicitado y el estado AVE informado sin confundirlos.

## 5. Game Mode convencional — API de fuentes HDMI externas

Estas funciones pertenecen al control de Game Mode convencional de fuentes externas conectadas por HDMI. Su disponibilidad en `libavoc.so` no las convierte en la API correcta para el reproductor interno de Moonlight.

### 5.1 Firmas C

```c
int avoc_set_game_mode(int save_type, int mode);
int avoc_get_game_mode(int save_type, int *mode);
int avoc_check_game_mode(void);
```

- `avoc_set_game_mode`: configura Game Mode para el ámbito de fuente/ajuste indicado por `save_type).
- `avoc_get_game_mode`: escribe el modo a través de `mode`; su retorno C es independiente del valor consultado.
- `avoc_check_game_mode`: operación de comprobación sin argumentos. No devuelve el estado consultado por `avoc_get_game_mode`; su resultado es el retorno de la operación Check.

### 5.2 Contratos D-Bus

| Método | Entrada | Salida |
|---|---|---|
| `SetGameMode` | `(ii)` | `(i)` |
| `GetGameMode` | `(i)` | `(ii)`: `(mode, return_value)` |
| `CheckGameMode` | `()` | `(i)` |
| `SetGameModeBySource` | `(iii)` | `(i)` |

Las funciones `SetGameMode`, `GetGameMode` y `CheckGameMode` no forman parte del flujo de control de Cloud Game Mode de Moonlight. **No deben llamarse desde el ciclo de vida del stream interno.** Tampoco se debe utilizar `CheckGameMode` como getter: no devuelve el campo `mode`.

## 6. Auto Motion Plus y otras funciones relacionadas

La librería examinada exporta los nombres:

- `avoc_get_auto_motion_plus`
- `avoc_set_auto_motion_plus`
- `avoc_check_auto_motion_plus`
- `avoc_check_auto_motion_plus_by_mode`

También contiene helpers proxy de reset de Auto Motion Plus, pero no se encontró un wrapper nativo exportado `avoc_reset_auto_motion_plus` en esta librería.

El daemon consulta el estado de Game Mode dentro de una política de Auto Motion Plus que también considera otras condiciones del televisor. Por tanto, existe una relación indirecta entre el estado de Game Mode y la política de movimiento, pero no se debe afirmar que activar Cloud Game Mode desactiva Auto Motion Plus incondicionalmente en todos los modelos.

No se incluyen prototipos C de Auto Motion Plus porque no se ha documentado aquí una reconstrucción ABI equivalente a la de Cloud Game Mode y Low Input Lag.

## 7. Reglas de integración en Moonlight

1. Utilizar exclusivamente Cloud Game Mode para el stream interno de Tizen.
2. Activar con `avoc_set_cloud_game_mode(1)` una vez que el inicio del reproductor/stream haya tenido éxito.
3. Desactivar con `avoc_set_cloud_game_mode(0)` después de liberar el reproductor.
4. Mantener la desactivación de seguridad en el supervisor de WMP para cierres inesperados.
5. Consultar `avoc_get_cloud_game_mode` para registrar el estado Cloud guardado por AVOC.
6. Consultar `avoc_get_low_input_lag_status` en debug para registrar el estado de latencia informado por AVE.
7. No usar `avoc_set_game_mode`, `avoc_get_game_mode` ni `avoc_check_game_mode` para el stream interno.
8. No confundir el retorno C con el valor escrito por un getter en su puntero de salida.
9. No confundir el estado Cloud Game Mode con el estado Low Input Lag de AVE.

## 8. Binarios examinados y alcance

### `libavoc.so`

| Propiedad | Valor |
|---|---|
| Formato | ELF32, little-endian |
| Arquitectura | ARM EABI5 |
| Build ID | `29524124928a5dc9412591fcf9a6554b37647ccd` |
| SHA-256 | `8ba4c80f0335432d33eec39421899289a62adbc99dc19c3ebc06054c32b990ca` |
| Tamaño | 599,916 bytes |

### `avocd`

| Propiedad | Valor |
|---|---|
| Formato | ELF32, little-endian |
| Arquitectura | ARM EABI5, soft-float |
| Build ID | `13e5b9adcf5c89d8ed832942d02ad0058f31cc1b` |
| SHA-256 | `cf83f9da421be7a0cdd24f5f364856111a657d5cf1ae50dbde958bec5abc9a9a` |
| Tamaño | 1,792,104 bytes |

No se proporcionaron modelo de TV, versión/build de firmware, fecha ni método de extracción. Por tanto, no se afirma que ambos archivos procedan de la misma imagen de firmware. Las firmas descritas son las verificadas en la librería examinada; la validación final de disponibilidad y comportamiento corresponde al dispositivo objetivo.

## 9. Resumen de firmas relevantes

| API C | Firma |
|---|---|
| Cloud Game Mode setter | `int avoc_set_cloud_game_mode(int onoff)` |
| Cloud Game Mode getter | `int avoc_get_cloud_game_mode(int *onoff)` |
| AVE Low Input Lag getter | `int avoc_get_low_input_lag_status(int *status)` |
| HDMI Game Mode setter | `int avoc_set_game_mode(int save_type, int mode)` |
| HDMI Game Mode getter | `int avoc_get_game_mode(int save_type, int *mode)` |
| HDMI Game Mode check | `int avoc_check_game_mode(void)` |

**Decisión para Moonlight:** Cloud Game Mode es la API de control del reproductor interno. Low Input Lag Status es la API de diagnóstico AVE. El Game Mode convencional y su Check corresponden al escenario de fuentes HDMI externas y quedan fuera del flujo de Moonlight.
