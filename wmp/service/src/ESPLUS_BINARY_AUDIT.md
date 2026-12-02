# ESPlus Player — auditoría binaria y decisiones de integración

> Documento de mantenimiento. Este archivo conserva los hallazgos obtenidos mediante inspección de los binarios ARM32 del SDK suministrados para este proyecto. No sustituye una auditoría de una versión distinta de ESPlus ni demuestra que todas las variantes del fabricante tengan la misma ABI.

## 1. Artefactos examinados y alcance

Binarios examinados:

| Archivo | SHA-256 | Alcance de esta auditoría |
|---|---|---|
| `libesplusplayer.so` | `023c0f522a2280a35ed4940744aaf3f02851362ee8d6ae2b840db2b89e180483` | API pública, conversión de paquetes, GstBuffer y rutas SET/cifrada/TrustZone |
| `libtrackrenderer.so` | `de98d77df2585582862661fa8f21654cd2bea6e8ed88e36cf6d741b53ac6cbac` | Entrega a appsrc y propagación de backpressure |
| `libplusplayer-core.so` | `cd149560cafd3ca3783a91b6101fa55af47be81ee18c759569645ff1a874d249` | Artefacto auxiliar disponible durante el análisis |

El binario `libesplusplayer.so` es ELF32 ARM EABI5, está stripped y tiene Build ID:

`6709b8348fe84501d605ddb1bfdcbee9780e98f7`

Los offsets que siguen corresponden a ese artefacto concreto. No deben trasladarse sin comprobación a otra versión, firmware, arquitectura o familia de ESPlus.

**Alcance positivo:** se auditó el camino convencional de vídeo SET invocado mediante `esplusplayer_submit_packet()`.

**Fuera del alcance positivo:** no se ha demostrado una política de reciclaje inmediato para ADD, paquetes cifrados ni TrustZone. Tampoco se ha demostrado que `stop()`, `close()` o `destroy()` sean, por sí solos, barreras de liberación de payloads externos.

## 2. Símbolos y puntos de entrada relevantes

En `libesplusplayer.so` se identificaron:

| Símbolo / rutina | Dirección observada | Observación |
|---|---:|---|
| `esplusplayer_submit_packet` | `0x4d4d0` (Thumb: `0x4d4d1`) | Entrada pública para paquete convencional |
| `esplusplayer_submit_encrypted_packet` | exportado | Ruta cifrada distinta |
| `esplusplayer_submit_trust_zone_packet` | exportado | Ruta TrustZone distinta |
| `convert_espacket_` | `0x514d0` | Conversión del paquete SET convencional |
| `EsPlayer::SubmitPacket` | `0x34d60` | Envío convencional al reproductor |
| `SubmitPacketCommon_` | `0x348c0` | Procesamiento común del GstBuffer |
| `GetGstBuffer_()` | `0x34630` | Construcción y copia a GstBuffer |
| `MakeGstBufferForEncryptedPacket_()` | `0x33e74` | Construcción de GstBuffer para ruta cifrada |
| `MakeGstBufferForTzHandle_()` | identificado | Construcción para ruta TrustZone |
| `UnsetTzQdata_()` | identificado | Limpieza de qdata asociada a TZ |
| `get_size_of_esplusplayer_es_packet` | `0x4cad9` | Devuelve 48 bytes |
| `get_size_of_esplusplayer_es_tz_packet` | `0x4cadc` | Devuelve 40 bytes |

En `libtrackrenderer.so`:

| Símbolo / rutina | Dirección observada | Observación |
|---|---:|---|
| `trackrenderer_submit_packet2` | `0x3babc` (Thumb: `0x3babd`) | Entrada interna del renderer; no es la API pública utilizada por Moonlight |
| `TrackRenderer::SubmitPacket` | `0x5002c` | Envío del GstBuffer |
| wrapper `GstAppsrcPushBuffer` | `0x34294` | Convierte el resultado de appsrc a booleano |

Las direcciones son referencias de análisis del binario suministrado, no direcciones virtuales que deban codificarse en el programa.

## 3. Copia y vida útil del payload convencional SET

### 3.1 Validaciones antes de la copia

En `convert_espacket_()`, dentro del intervalo aproximado `0x514d0–0x51aa0`, existen validaciones anteriores a la copia. Entre ellas se comprueban el tamaño del buffer y el puntero del payload. Por tanto, no debe documentarse que toda llamada ejecuta incondicionalmente un memcpy.

Esto importa por dos motivos:

1. Una llamada con `buffer_size == 0` o `buffer == NULL` puede tomar una salida de error antes de construir el almacenamiento interno.
2. La vida útil de todos los datos externos que el conversor lea durante la llamada debe cubrir, como mínimo, la duración completa de la llamada, incluso cuando posteriormente el payload se copie.

La ruta de vídeo del adaptador rechaza actualmente payload nulo o vacío antes de entrar en ESPlus.

### 3.2 Copia del payload

Para el camino convencional SET válido, `convert_espacket_()`:

1. Reserva almacenamiento interno mediante `operator new[]`.
2. Construye el control de propiedad compartida asociado al almacenamiento.
3. Copia el payload suministrado por el llamador al almacenamiento interno mediante la rutina de copia identificada en el call site (llamada en torno a `0x5151a`, resuelta como copia tipo `memcpy`).
4. Continúa la conversión y el envío al renderer con el almacenamiento interno.

La consecuencia relevante para Moonlight es acotada: **en esta ruta SET convencional, el payload original suministrado por Moonlight puede dejar de estar vivo cuando retorna la llamada síncrona a `esplusplayer_submit_packet()`, porque ESPlus ya ha realizado su copia interna antes de entregar el GstBuffer al procesamiento posterior.**

No significa que ESPlus haya terminado de reproducir el paquete al retornar. Significa que la memoria original del llamador ya no es la memoria que utiliza el procesamiento asíncrono posterior.

### 3.3 Segunda copia a GstBuffer

En `GetGstBuffer_()`, intervalo aproximado `0x34630–0x348b0`, se observa la creación de un `GstBuffer`, su mapeo y la copia del payload al almacenamiento del buffer GStreamer.

Así, el flujo convencional observado tiene almacenamiento interno separado del payload original y posteriormente un GstBuffer con almacenamiento propio.

Esta evidencia es la base para permitir el reciclaje del buffer de Moonlight al retorno de la llamada convencional SET. No debe generalizarse a las otras entradas públicas.

### 3.4 Metadatos auxiliares

La copia del campo `buffer` no demuestra por sí sola la propiedad de cualquier puntero auxiliar del descriptor. El descriptor puede contener metadatos de color/HDR u otros campos que el conversor consulte durante la llamada.

Por eso el adaptador de vídeo actual exige que los campos de metadatos externos que no forman parte del payload estén vacíos:

- `matroska_color_info == 0`
- `hdr_metadata_size == 0`
- `hdr_metadata == NULL`

Si en el futuro se habilita el envío de metadatos externos, hay que auditar su lectura y vida útil campo por campo. La regla mínima es mantener vivos tanto el descriptor como todos los objetos apuntados por él hasta que retorne la llamada nativa. No basta con mantener vivo únicamente `packet.buffer`.

## 4. GstAppSrc y significado de BACKPRESSURE

En `libtrackrenderer.so`, el wrapper `GstAppsrcPushBuffer` alrededor de `0x34294` llama a `gst_app_src_push_buffer` y convierte `GST_FLOW_OK` (cero) en booleano verdadero; los demás resultados se convierten en falso.

`TrackRenderer::SubmitPacket()` comprueba ese resultado. Si el push no tiene éxito, establece el estado de retorno 3 (BACKPRESSURE) y retorna.

La ruta convencional trabaja con un GstBuffer ya separado del payload original. Por ello, un retorno BACKPRESSURE no significa que el buffer original de Moonlight haya quedado parcialmente aceptado ni que pueda reutilizarse antes del retorno: el llamador conserva su propiedad durante toda la llamada y puede devolverlo al pool una vez que la llamada retorna.

En el transporte asíncrono del proyecto se conserva, además, el mismo access unit durante los reintentos de BACKPRESSURE. No se descartan arbitrariamente unidades dependientes ni se solicita un IDR como sustituto de la continuidad del GOP. Si la presión persiste hasta el timeout configurado, se termina el stream de forma explícita.

No debe inferirse que el código BACKPRESSURE revela la profundidad exacta de la cola interna de ESPlus. No existe en esta API una métrica fiable de esa profundidad.

## 5. Rutas cifrada y TrustZone: no extrapolar

Las entradas cifrada y TrustZone tienen constructores de GstBuffer y tratamiento diferenciados:

- `MakeGstBufferForEncryptedPacket_()` para paquetes cifrados.
- `MakeGstBufferForTzHandle_()` y `UnsetTzQdata_()` para TrustZone.

Estas rutas pueden transportar handles, descriptores o referencias a estado de sesión/DRM/TZ. La copia del campo `buffer` en la ruta SET normal no prueba que esos recursos especiales hayan sido copiados ni liberados.

Durante el análisis se identificó una ruta de liberación de handle en torno a `0x3bc02`, pero no se completó una auditoría del ciclo de vida de todos los handles, sesiones y errores de las rutas cifrada/TZ. Por tanto:

- No reciclar handles TZ como si fueran payloads convencionales.
- No asumir que `release_handle` cubre todas las salidas y estados de error.
- No inferir que `close()` libera sincrónicamente todos los recursos externos.
- No conectar estas APIs al ring SPSC convencional sin una auditoría separada de adquisición, transferencia, liberación y barreras de cierre.

El tamaño observado para `esplusplayer_es_tz_packet` es 40 bytes. Es un dato de ABI, no una prueba de propiedad ni de liberación de sus handles.

## 6. Discrepancia de tamaños: 48 bytes y descriptor local de 112 bytes

El binario suministrado devuelve:

- `get_size_of_esplusplayer_es_packet() == 48` (`0x30`).
- `get_size_of_esplusplayer_es_tz_packet() == 40` (`0x28`).

El descriptor `set_packet_t` utilizado por el adaptador del proyecto tiene 112 bytes. No se debe concluir que pasar un objeto local mayor sea siempre correcto, ni que el callee vaya a copiar necesariamente 112 bytes.

La inspección de la ruta convencional SET indica que el wrapper consume el prefijo de campos hasta el final del campo situado en offset `0x2c`; el prefijo ABI declarado por el SDK mide 48 bytes. El tamaño local de 112 bytes corresponde al descriptor extendido del adaptador, no al tamaño que la función pública afirma requerir.

Decisión de integración:

1. No reducir el descriptor local a 48 bytes sin comprobar todos sus campos y alineamientos.
2. No usar `sizeof(set_packet_t)` como sustituto del tamaño ABI nativo.
3. Consultar el tamaño exportado en runtime.
4. Exigir el prefijo SET esperado de 48 bytes.
5. Comprobar explícitamente los offsets y el tamaño local del descriptor.
6. Si la biblioteca informa un tamaño distinto, rechazar la habilitación del transporte en vez de adivinar.

La validación de runtime implementada en `wmp_esplus_adapter_validate_video_packet_abi()` codifica estas condiciones. El valor TZ se consulta y registra si la función está exportada, pero la ruta TZ permanece deshabilitada.

## 7. Decisiones de arquitectura derivadas de la auditoría

### 7.1 Pool y ring SPSC son propiedades distintas

El ring contiene descriptores; el pool contiene la memoria de payload. El slot del ring no es propietario del almacenamiento nativo y el buffer no debe reciclarse solo porque se haya copiado el descriptor a una variable local.

El consumidor usa `video_transport_peek()` y mantiene el slot actual sin avanzar `tail` durante el envío y todos sus reintentos. Solo después de que la llamada nativa termina ejecuta la liberación del slot y devuelve el buffer al pool.

Los caminos de drenado de stop/rebuild pueden retirar slots sin submit porque el consumidor está detenido/pausado y esos paquetes se descartan deliberadamente como parte de la transición de ciclo de vida, no por presión ordinaria del renderer.

### 7.2 Productor y consumidor

El ring SPSC depende de un único productor (el hilo de decodificación Moonlight que invoca `submitDecodeUnit`) y un único consumidor (el hilo de transporte ESPlus). La publicación del productor usa release y la lectura del consumidor acquire; la liberación de `tail` usa release.

Si en el futuro se introduce otro productor, esta estructura deja de ser SPSC y debe rediseñarse o serializarse explícitamente.

### 7.3 Backpressure

No sobrescribir slots ni reciclar payloads pendientes. Mantener el mismo access unit durante el reintento. No saltar a paquetes posteriores del mismo GOP mientras el actual está bloqueado. Un timeout persistente debe producir un error fatal controlado, no pérdida silenciosa de referencias.

### 7.4 Cierre y rebuild

El orden importa: detener/pausar productores, esperar a que no haya submit en vuelo, drenar el ring, unir el consumidor y solo entonces cerrar/destruir ESPlus y liberar el pool.

No utilizar `stop()` o `close()` como una barrera de payload sin una demostración específica del binario para la ruta y versión correspondiente.

### 7.5 Frame pacing

Esta auditoría de copia/propiedad no demuestra que `esplus_frame_pace()` sea seguro desde un hilo distinto, ni que la temporización de entrega al renderer deba regularse mediante sleeps fijos.

Por ello la Etapa 1 valida únicamente transporte, ownership y backpressure. El pacing adaptativo y la corrección del reloj maestro son trabajo separado y no deben mezclarse con la prueba de vida útil de los buffers.

## 8. Reglas para futuras modificaciones

Antes de cambiar la integración, comprobar:

- [ ] ¿Se mantiene la misma biblioteca? Comparar Build ID y SHA-256.
- [ ] ¿Se mantiene la misma familia ABI (SET o ADD)?
- [ ] ¿La entrada sigue siendo `esplusplayer_submit_packet()` convencional?
- [ ] ¿Se han introducido punteros auxiliares o metadatos externos?
- [ ] ¿Se mantiene la copia síncrona completa antes de retornar?
- [ ] ¿Se han comprobado todos los retornos tempranos y errores de asignación?
- [ ] ¿Se mantiene la propiedad del slot y del payload durante BACKPRESSURE?
- [ ] ¿Se ha demostrado la liberación de handles antes de reciclar recursos TZ/cifrados?
- [ ] ¿El tamaño ABI se consulta en runtime y se compara con el layout esperado?
- [ ] ¿El cierre espera a que no existan productores ni submits en vuelo?

**No relajar el gate SET ni ampliar el pool a ADD, cifrado o TrustZone basándose únicamente en que sus estructuras parezcan similares.** Se requiere evidencia del binario exacto y del ciclo de vida de cada recurso.

## 9. Estado de validación

La inspección descrita es análisis estático del binario suministrado y del código fuente del adaptador. No equivale a una compilación con el SDK Tizen ni a una prueba en televisor.

A fecha de esta documentación, siguen pendientes:

- Compilación con el toolchain Tizen de destino.
- Pruebas sostenidas en televisor con H.264 y HEVC.
- Pruebas de presión/backpressure y agotamiento del pool.
- Pruebas de stop y rebuild con submit en vuelo.
- Auditoría independiente del binario ADD.
- Auditoría completa de handles/sesión DRM/TrustZone.

Cualquier cambio de binario debe considerarse una nueva auditoría: conservar este documento como historial, añadir el nuevo Build ID/hash y actualizar los offsets y conclusiones solo después de verificarlos.
