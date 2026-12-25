..
   SPDX-License-Identifier: GPL-2.0-or-later

virtio-fs
=========

virtio-fs shares a directory tree of the host with the guest. The guest uses
it like a local file system. Linux has a driver since version 5.4, and for
Windows there is one in the virtio-win package, which needs WinFsp.

There are two devices. ``vhost-user-fs-pci`` is a front end for a daemon,
virtiofsd, which does the actual work and needs access to the guest's memory.
``virtio-fs-pci``, described here, is built into QEMU. It is available on
macOS and iOS hosts, where an app may neither be able to start another process
nor to share memory with it.

Usage
-----

.. parsed-literal::

   |qemu_system| -device virtio-fs-pci,tag=share,path=/Users/me/shared ...

In a Linux guest::

   mount -t virtiofs share /mnt

``tag``
  Name under which the guest finds the directory, of up to 36 bytes.

``path``
  Directory on the host. The guest cannot reach files outside of it, not even
  through symbolic links: these are for the guest to follow, within its own
  file system.

``readonly=on|off``
  Whether to refuse all changes. The default is ``off``.

``cache=auto|always|never``
  What the guest may keep in its page cache, and for how long. With ``auto``,
  the default, it asks for the attributes of a file again after a second, and
  notices when a file has changed on the host at the latest when it is opened.
  With ``always``, it assumes that nothing changes on the host. With
  ``never``, it asks the host each time.

``uid=N``, ``gid=N``
  What the guest sees as owner and group of files that belong to the user who
  runs QEMU. By default, these are the IDs that the file has on the host. If
  the guest's user has other IDs, they can be given here, so that this user has
  access to the files and creates files without an attribute for the owner.

``num-request-queues=N``, ``queue-size=N``
  Number and size of the queues. A single read or write is at most as many
  pages long as the queue size, and no longer than 1 MiB.

Ownership and permissions
-------------------------

QEMU does not run as root, so all files that the guest creates belong to the
user who runs QEMU. The host file has the permissions that the guest gives it,
except that its owner always has access. What cannot be represented like that is
kept in extended attributes: other owners and groups, the set-user-ID,
set-group-ID and sticky bits, and the type of FIFOs, sockets and device nodes,
which are empty regular files on the host. The attributes are the same as those
that virtio-9p uses with ``security_model=mapped-xattr``, so directories can be
shared with either of the two.

Symbolic links are created as such on the host. Programs on the host that open
files in a directory shared with an untrusted guest should be aware of that.

The guest's extended attributes in the ``user`` namespace are attributes of the
host file. Those in the ``security`` and ``trusted`` namespaces are kept under a
different name. The host's own attributes are not visible for the guest.

Limitations
-----------

- Migration, and with it saving the state of the virtual machine, is not
  possible while the guest has the directory mounted.
- POSIX ACLs, ``O_TMPFILE`` and DAX are not available. File locks do not have an
  effect on the host.
- The host's file systems are usually not case sensitive.
- The target of a symbolic link can have 1023 bytes.
