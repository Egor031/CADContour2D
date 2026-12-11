# Запуск последовательной разработки CADContour2D

Выполни один шаг последовательной разработки CADContour2D из выделенного checkout
`codex/development`. Прочитай `AGENTS.md` и вызови
`./tools/development_queue/queue.ps1 -Action Start` из корня checkout.

При `awaiting-answer` сообщи открытые вопросы из `questions` и путь `answers`.
При `awaiting-acceptance` укажи `head` и путь `review`. При другом статусе вместо
`started` кратко сообщи причину остановки. Во всех этих случаях заверши чат.

При `started` прочитай один файл инструкций по полю `role`.

- `specify` → `docs/development-roles/specifier.md`
- `implement` → `docs/development-roles/implementer.md`
- `review` → `docs/development-roles/reviewer.md`

Используй `id` из ответа и читай материалы этапа по инструкциям своей роли.
Запиши результат в `report` и вызови `./tools/development_queue/queue.ps1 -Action Finish`
с `-RunId` из ответа, выбранным `-Outcome` и полным SHA в `-Commit`, если это
требуется для исхода.
При временном препятствии запиши причину и фактически выполненные проверки,
затем используй `retry`, если состояние checkout позволяет.

Сообщи этап, роль, результат и следующий статус. Если `Finish` вернул фазу
`accept`, укажи полный SHA и путь к текущему `report`. Заверши чат.
Следующий запуск выполнит планировщик Codex по расписанию.
