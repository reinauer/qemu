/*
 * QTest testcase for the CMD646 IDE controller of the sun4u machine
 *
 * Copyright (c) 2026 Stefan Reinauer
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"
#include "migration/migration-qmp.h"
#include "migration/migration-util.h"
#include "hw/pci/pci_regs.h"

#define PCI_CONFIG      0x1fe01000000ULL
#define PCI_IO          0x1fe02000000ULL

#define BRIDGE          PCI_CONFIG_ADDR(0, 1, 1)
#define IDE             PCI_CONFIG_ADDR(1, 3, 0)
#define PCI_CONFIG_ADDR(bus, slot, fn) \
    (PCI_CONFIG + ((bus) << 16) + ((slot) << 11) + ((fn) << 8))

/* The registers of the first drive */
#define IDE_IO          0x1000
#define IDE_FEATURES    (PCI_IO + IDE_IO + 1)
#define IDE_COUNT       (PCI_IO + IDE_IO + 2)
#define IDE_SELECT      (PCI_IO + IDE_IO + 6)
#define IDE_STATUS      (PCI_IO + IDE_IO + 7)

#define CFR             0x50
#define CFR_INTR_CH0    0x04
#define MRDMODE         0x71
#define MRDMODE_INTR_CH0 0x04

#define ARGS "-M sun4u -nodefaults " \
             "-drive if=ide,index=0,format=raw,file=null-co://"

static bool latched(QTestState *s)
{
    bool cfr = qtest_readb(s, IDE + CFR) & CFR_INTR_CH0;
    bool mrdmode = qtest_readb(s, IDE + MRDMODE) & MRDMODE_INTR_CH0;

    /* Two views of the same bit */
    g_assert_cmpint(cfr, ==, mrdmode);
    return cfr;
}

static bool interrupt(QTestState *s)
{
    return qtest_readb(s, IDE + PCI_STATUS) & PCI_STATUS_INTERRUPT;
}

static void setup(QTestState *s)
{
    qtest_writeb(s, BRIDGE + PCI_PRIMARY_BUS, 0);
    qtest_writeb(s, BRIDGE + PCI_SECONDARY_BUS, 1);
    qtest_writeb(s, BRIDGE + PCI_SUBORDINATE_BUS, 1);
    qtest_writeb(s, BRIDGE + PCI_IO_BASE, 0x00);
    qtest_writeb(s, BRIDGE + PCI_IO_LIMIT, 0xf0);
    qtest_writeb(s, BRIDGE + PCI_COMMAND,
                 PCI_COMMAND_IO | PCI_COMMAND_MASTER);

    g_assert_cmphex(qtest_readb(s, IDE + PCI_VENDOR_ID), ==, 0x95);
    g_assert_cmphex(qtest_readb(s, IDE + PCI_DEVICE_ID), ==, 0x46);
    qtest_writeb(s, IDE + PCI_BASE_ADDRESS_0, IDE_IO & 0xff);
    qtest_writeb(s, IDE + PCI_BASE_ADDRESS_0 + 1, IDE_IO >> 8);
    qtest_writeb(s, IDE + PCI_COMMAND, PCI_COMMAND_IO);
}

static void set_features(QTestState *s)
{
    qtest_writeb(s, IDE_SELECT, 0xa0);
    qtest_writeb(s, IDE_FEATURES, 0x03);
    qtest_writeb(s, IDE_COUNT, 0x00);
    qtest_writeb(s, IDE_STATUS, 0xef);
}

static void read_status(QTestState *s)
{
    /* DRDY, but neither BSY nor ERR */
    g_assert_cmphex(qtest_readb(s, IDE_STATUS) & 0xc1, ==, 0x40);
}

static void test_latch(void)
{
    QTestState *s = qtest_init(ARGS);

    setup(s);
    g_assert_false(latched(s));
    g_assert_false(interrupt(s));

    set_features(s);
    g_assert_true(latched(s));
    g_assert_true(interrupt(s));

    /* This releases the line of the drive, but does not clear the bit */
    read_status(s);
    g_assert_true(latched(s));
    g_assert_false(interrupt(s));

    /* The next interrupt comes through, although the bit is still set */
    set_features(s);
    g_assert_true(interrupt(s));

    qtest_writeb(s, IDE + CFR, CFR_INTR_CH0);
    g_assert_false(latched(s));
    g_assert_false(interrupt(s));

    qtest_quit(s);
}

static void test_migrate(const void *data)
{
    bool line = GPOINTER_TO_INT(data);
    g_autofree char *dir = g_dir_make_tmp("cmd646-test-XXXXXX", NULL);
    g_autofree char *uri = g_strdup_printf("unix:%s/socket", dir);
    g_autofree char *path = g_strdup_printf("%s/socket", dir);
    QTestState *from = qtest_init(ARGS);
    QTestState *to = qtest_init(ARGS " -incoming defer");

    setup(from);
    set_features(from);
    if (!line) {
        read_status(from);
    }

    migrate_incoming_qmp(to, uri, NULL, "{}");
    migrate_qmp(from, to, uri, NULL, "{}");
    wait_for_migration_complete(from);
    wait_for_migration_complete(to);

    g_assert_true(latched(to));
    g_assert_cmpint(interrupt(to), ==, line);

    /* A write of 0 changes no bit, but computes the interrupt again */
    qtest_writeb(to, IDE + CFR, 0);
    g_assert_true(latched(to));
    g_assert_cmpint(interrupt(to), ==, line);

    read_status(to);
    g_assert_false(interrupt(to));
    set_features(to);
    g_assert_true(interrupt(to));

    qtest_quit(to);
    qtest_quit(from);
    unlink(path);
    rmdir(dir);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    qtest_add_func("/cmd646/latch", test_latch);
    qtest_add_data_func("/cmd646/migrate/line-low", GINT_TO_POINTER(false),
                        test_migrate);
    qtest_add_data_func("/cmd646/migrate/line-high", GINT_TO_POINTER(true),
                        test_migrate);

    return g_test_run();
}
