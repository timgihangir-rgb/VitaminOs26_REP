/* programs/common/personalconf.h — личный конфиг приложения от его самого.
 *
 * Каждая программа хранит свои настройки в личном файле домашнего каталога
 * (~/term.conf, ~/gfx.conf, ~/audio.conf). Файл создаётся самой программой
 * при первом запуске из встроенного текста по умолчанию (сгенерированного
 * из config/*.conf в conf_defaults.h), поэтому новый пользователь получает
 * рабочие настройки без отдельной посевки ядром или установщиком.
 *
 * Чужие пути не трогаем: создаём файлы только внутри /root/ и /home/.
 */

#ifndef VITA_PERSONALCONF_H
#define VITA_PERSONALCONF_H

#include "vitauser.h"

/* Разрешён ли путь для личной записи: только домашние каталоги. */
static int personal_conf_allowed(const char *path) {
    static const char home[] = "/home/";
    static const char root[] = "/root/";
    int i = 0;
    while (home[i] && path[i] == home[i])
        i++;
    if (home[i] == 0)
        return 1;
    i = 0;
    while (root[i] && path[i] == root[i])
        i++;
    return root[i] == 0;
}

/* Создаёт файл со значением text, только если его ещё нет. Существующий
   личный конфиг никогда не перезаписывается. */
static void personal_conf_ensure(const char *path, const char *text) {
    char probe;
    int fd;
    long w;
    unsigned long n = 0;

    if (!path || !text || !personal_conf_allowed(path))
        return;
    if (abi_vfs_read(path, &probe, 0) >= 0)
        return;
    while (text[n])
        n++;
    fd = (int)abi_open(path, O_WRONLY | O_CREAT);
    if (fd < 0)
        return;
    w = abi_write(fd, (void *)text, n);
    (void)w;
    abi_close(fd);
}

#endif /* VITA_PERSONALCONF_H */
