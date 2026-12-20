.. SPDX-License-Identifier: GPL-2.0
.. include:: ../disclaimer-sp.rst

:Original: Documentation/process/coding-assistants.rst

.. _sp_coding_assistants:

Asistentes IA para programación
+++++++++++++++++++++++++++++++

Este documento ofrece orientación para las herramientas de IA y los
desarrolladores que se asistan de IA para contribuir al kernel de Linux.

Las herramientas de IA que ayudan con el desarrollo del kernel de Linux
deben seguir el proceso estándar de desarrollo del kernel:

* Documentation/process/development-process.rst
* Documentation/process/coding-style.rst
* Documentation/process/submitting-patches.rst

Para instrucciones sobre contenido generado por asistentes de programación
con IA, consulte:

* Documentation/process/generated-content.rst

Requisitos legales y de licencia
================================

Todas las contribuciones deben cumplir con los requisitos de licencia del
kernel:

* Todo el código debe ser compatible con GPL-2.0-only
* Utilice los identificadores de licencia SPDX apropiados
* Consulte Documentation/process/license-rules.rst para más detalles

Signed-off-by y el Certificado de Origen del Desarrollador
===========================================================

Los agentes de IA NO DEBEN añadir etiquetas Signed-off-by. Solo los
humanos pueden certificar legalmente el Developer Certificate of Origin
(DCO). El remitente humano es responsable de:

* Revisar todo el código generado por IA
* Asegurar el cumplimiento de los requisitos de licencia
* Añadir su propia etiqueta Signed-off-by para certificar el DCO
* Asumir la total responsabilidad de la contribución

Procedimiento para encontrar y corregir errores
================================================

Cuando se emplee un asistente de IA para encontrar y corregir errores,
este **DEBE** seguir como mínimo los siguientes pasos:

1. Antes de comenzar, leer toda la documentación del proceso listada
   anteriormente, así como cualquier otro documento mencionado en la
   orden del usuario. No se puede simplemente confiar en partes aisladas
   encontradas por búsqueda de palabras clave.
2. Anotar el ID del commit y localizar un error (bug) según las
   instrucciones.
3. Para cualquier error encontrado que no sea trivial, verificar que
   parece real, intentando reproducirlo como demostración (reproductor).
   La ausencia de esto puede causar que el reporte sea ignorado, ya que
   muchos informes de errores no verificados enviados a los maintainers
   resultan ser inválidos. Detenerse aquí si finalmente parece incorrecto.
4. Escribir código que arregle el error. Esta parte no es opcional: salvo
   en casos muy raros, un asistente de IA capaz de encontrar un error es
   capaz de corregirlo. Nótese que las correcciones escritas en la misma
   sesión utilizada para encontrar el error generalmente conducirán a
   correcciones mejores y más precisas, ya que el contexto de razonamiento
   del LLM permanece presente.
5. Compilar y verificar que la corrección funciona, ya sea usando el
   reproductor o ejecutando un análisis completo nuevamente; descartar
   cualquier corrección que no funcione e intentar otra. La corrección no
   debe añadir advertencias de compilación y debe pasar las comprobaciones
   de checkpatch.pl (ver submitting-patches.rst).
6. Hacer commit de la corrección funcional con un mensaje detallado que
   describa el problema, la solución y una etiqueta Fixes. No añadir una
   etiqueta Signed-off-by.
7. Identificar a los maintainers y listas usando
   scripts/get_maintainer.pl.
   Documentation/process/security-bugs.rst muestra cómo hacerlo.
8. Indicar lo que no se pudo hacer. Si la corrección no pudo compilarse
   o probarse, o si no se pudo producir un reproductor, decirlo
   explícitamente: los maintainers actualmente pierden demasiado tiempo
   analizando informes no verificados y correcciones no probadas.
9. Leer Documentation/process/threat-model.rst para determinar si el error
   es una vulnerabilidad o un error normal, y dejar el resultado al
   usuario para su revisión (el asistente nunca debe enviar nada por sí
   mismo). Los errores normales se envían como se describe en
   Documentation/process/submitting-patches.rst, las vulnerabilidades como
   se describe en Documentation/process/security-bugs.rst.
