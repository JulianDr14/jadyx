# Cuelgues de GPU en D3D12: cómo encontrarlos

Leer esto antes de investigar un `DEVICE_HUNG` (`0x887A0006`) o cualquier
`device removed`. Al final está el registro de casos: añadir ahí cada uno que se resuelva.

## Orden de trabajo

1. **Validación de la API primero.** En PC, `debug_layer=1` en `boot.cfg` y repetir hasta el
   cuelgue. Al final del volcado, el log lista todos los errores distintos:
   `D3D12 debug layer: N different errors before the removal`. Descartar cada uno, aunque haya
   salido una sola vez y varios segundos antes. Un `[ID]` de error nunca es ruido hasta
   demostrarlo.
2. **Qué ejecutaba la GPU.** Otra ejecución con `dred=1,gpu_breadcrumbs=1` y sin la capa de
   depuración. Buscar `NEVER FINISHED` y `D3D12 GPU hang: its pipeline`.
3. **Comparar varios cuelgues.** Con dos o tres logs, buscar el draw que está en todos, no el
   comando culpado en cada uno. Mirar su topología, etapas, formatos y número de índices.
4. **Confirmar la causa.** Omitir en el código los draws de ese vertex shader, solo para la prueba.
   Si el cuelgue desaparece, es él. Si sigue, ese draw no es la causa. No dejar la prueba en la rama.
5. **Buscar la decisión duplicada.** Si el PSO y el draw no coinciden, preguntar quién decide
   cada lado. El arreglo es que lo decida uno solo, no copiar la condición en el otro.

## Señales que engañan

- **El comando que no terminó no es siempre el culpable.** La GPU trabaja en paralelo y un draw
  inválido puede dejarla mal y colgarla en otro posterior.
- **"El log está limpio" hay que comprobarlo**: buscar `debug layer [` y revisar cada ID.
- **Un síntoma que coincide en el tiempo** (más draws de stencil, resolución dinámica) señala la
  zona del juego, no la causa.
- **La captura desde el menú no sirve** si el cuadro que cuelga es el que se quiere capturar.
- **La validación en GPU** (`debug_layer=gbv`) puede ser tan lenta que no se llegue a la escena.
- **La Series no tiene capa de depuración ni breadcrumbs de DRED**: reproducir en PC.

## Casos

### Parches sin teselación (28 dic 2026)

**Síntoma.** Cuelgue `0x887A0006` en PC (AMD) y Series al llegar siempre a la misma zona de un
juego. DRED no daba fallo de página. El comando culpado cambiaba: una copia de buffer, un blit
nuestro o un draw de sombras.

**Causa raíz.** El juego dibuja un objeto con topología de parches y sin shaders de teselación.
El backend decidía la topología en dos sitios con reglas distintas:

- al crear el PSO, veía que no había teselación y lo creaba de tipo punto;
- al dibujar, solo miraba el registro del juego y fijaba una lista de parches.

En D3D12 esa combinación no está definida. El renderer de Vulkan no tiene el problema porque
decide la topología una sola vez, en el pipeline.

**Cómo se encontró.** El mismo draw (`topology=14`, solo vertex shader) aparecía en los 12 logs
de PC con cuelgue. La capa de depuración ya lo había avisado seis segundos antes de uno de ellos,
con el error `611` (`PRIMITIVE_TOPOLOGY_MISMATCH_PIPELINE_STATE`), pero esa ejecución se dio por
limpia. Haber leído ese error habría ahorrado casi toda la búsqueda.

**Arreglo.** `GraphicsPipeline` decide el tipo una vez, al construirse (`TopologyType`). El PSO lo
usa, y los draws obtienen de él su topología con `DrawTopology`
(`d3d12_primitive_topology.h`), que no puede devolver una de otro tipo. Los parches sin teselación
se dibujan como puntos, igual que en Vulkan. No se sabe qué hace con ellos el hardware original.

**Para que no vuelva.**

- Un `static_assert` prueba todas las combinaciones de tipo, topología y tamaño de parche. Si una
  no es válida, no compila. No cuesta nada al ejecutar.
- Si un draw recibe un pipeline hecho para otra clase de primitivas, se dibuja con una topología
  válida y queda en el informe de errores: `draw topology X on a pipeline of topology type Y`.
  Funciona también en la Series, sin claves de diagnóstico.
- Tras un cuelgue, el log repite al final los errores de la capa de depuración, o recuerda
  activarla.

**Descartado por el camino**, con prueba: copias entre profundidad y color, memoria de render
targets compartida, compactación de heaps y división de caras de stencil. Los cambios y las opciones
de esas pruebas se quitaron.

**Estado.** Probado en PC (AMD) en dos partidas, la segunda ya sin los cambios descartados: ambas
pasaron la zona del cuelgue sin `device removed`, y el log muestra el objeto resuelto como puntos.
Pendiente en la Series.
