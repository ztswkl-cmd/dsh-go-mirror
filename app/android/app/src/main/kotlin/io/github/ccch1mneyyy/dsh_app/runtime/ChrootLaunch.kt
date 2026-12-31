package io.github.ccch1mneyyy.dsh_app.runtime

import android.os.Process as AndroidProcess
import java.io.File
import java.util.concurrent.TimeUnit
import kotlin.concurrent.thread

/**
 * The root-chroot launch: a real mount namespace + chroot instead of PRoot's
 * syscall translation. Only the mount/chroot step needs uid 0 (through `su`);
 * the engine itself is dropped back to this app's uid before exec, so file
 * ownership and every existing ownership/cleanup path stay unchanged.
 *
 * The guest sees the rootfs as its own `/` — no proot argv, no Direct preload.
 */
object ChrootLaunch {
    const val LIBRARY = "libdsh-chroot.so"
    const val FAILED = "chrootFailed"
    const val UNSUPPORTED = "chrootUnsupported"
    const val NOT_BUNDLED = "chrootNotBundled"
    const val NO_ROOT = "chrootNoRoot"
    const val API_TOO_OLD = "chrootApiTooOld"

    class Unsupported(reason: String) : IllegalArgumentException("chroot: unsupported launch ($reason)")

    /** The engine relies on these inside the rootfs; a runtime without them cannot start chrooted. */
    private val REQUIRED_GUEST = listOf("usr/local/bin/dsh", "bin/sh", "bin/bash", "usr/bin/env")

    /**
     * System views the guest cannot do without. The helper creates the guest-side
     * mount points; these host paths are bound onto them.
     */
    private fun fixedMounts(): List<Pair<String, String>> = listOf(
        "/system" to "/system",
        "/apex" to "/apex",
    )

    /**
     * Translate the prepared PRoot argv (placeholders already expanded) into the
     * helper's own argv. Only the runtime's fixed launch shape is understood;
     * anything else is [Unsupported] and the caller stays on the previous method.
     *
     * [suPath] launches the helper as uid 0; the helper then drops back to this
     * app's uid/gid and supplementary groups (AID_INET among them — without them
     * the guest cannot open a socket) before exec.
     */
    fun plan(
        rootfs: String,
        nativeLibraryDir: String,
        argv: List<String>,
        safe: Boolean,
        suPath: String = "su",
    ): List<String> {
        if (safe) throw Unsupported("safe")
        if (!File(nativeLibraryDir, LIBRARY).isFile) throw Unsupported("helper")
        if (!rootfs.startsWith('/') || rootfs == "/" || rootfs.contains(':') || rootfs.contains('"') || rootfs.contains("'")) {
            throw Unsupported("rootfs")
        }
        for (path in REQUIRED_GUEST) {
            if (!File(rootfs, path).exists()) throw Unsupported("guest:$path")
        }

        val envAt = argv.indexOf("/usr/bin/env")
        if (envAt <= 0 || argv.getOrNull(envAt + 1) != "-i") throw Unsupported("command")
        val guestEnvMap = linkedMapOf<String, String>()
        var at = envAt + 2
        while (at < argv.size && argv[at].contains('=')) {
            val pair = argv[at].split('=', limit = 2)
            if (!Regex("[A-Za-z_][A-Za-z0-9_]*").matches(pair[0])) throw Unsupported("env:${pair[0]}")
            guestEnvMap[pair[0]] = pair[1]
            at++
        }
        val guestEnv = guestEnvMap.map { "${it.key}=${it.value}" }
        if (argv.getOrNull(at) != "/bin/sh" || argv.getOrNull(at + 1) != "-c" || at + 2 >= argv.size) {
            throw Unsupported("command")
        }
        val script = argv[at + 2]

        // The PRoot argv's fixed mounts are replaced by the helper's own proc/sys/dev
        // setup; only binds the runtime adds (phone storage, workspace) pass through.
        val mounts = ArrayList<String>()
        val seen = HashSet<String>()
        fun addMount(value: String) {
            val parts = value.split(':')
            if (parts.size !in 1..2 || parts.any { !it.startsWith('/') }) return
            val host = parts[0].trimEnd('/').ifEmpty { "/" }
            val guest = parts.getOrElse(1) { parts[0] }.trimEnd('/').ifEmpty { "/" }
            // Only skip the same-path rootfs alias itself; binds whose HOST lives under
            // rootfs (empty dir masking /sys/fs/selinux, persistent /dev/shm, etc.) are
            // real host directories for us and must be kept.
            if (host == rootfs && guest == rootfs) return
            if (!seen.add(guest)) return
            mounts += "$host:$guest"
        }
        var index = 0
        while (index < envAt) {
            val arg = argv[index]
            val value = when {
                (arg == "-b" || arg == "--bind") && index + 1 < envAt -> {
                    val v = argv[index + 1]
                    index += 2
                    v
                }
                arg.startsWith("--bind=") -> {
                    index++
                    arg.substringAfter('=')
                }
                else -> {
                    index++
                    null
                }
            }
            if (value == null) continue
            if (value.startsWith("/proc/self/fd") || value == "/dev" || value == "/proc" || value == "/sys") continue
            addMount(value)
        }
        for ((host, guest) in fixedMounts()) if (seen.add(guest)) mounts += "$host:$guest"

        val uid = AndroidProcess.myUid().toString()
        // android.os.Process exposes only the uid and Os has no getgroups(), so the
        // gid and the supplementary groups come from /proc/self/status. They matter:
        // AID_INET among them is what lets the guest open a socket.
        val status = runCatching { File("/proc/self/status").readText() }.getOrDefault("")
        val gid = Regex("^Gid:\\s*(\\d+)", RegexOption.MULTILINE).find(status)?.groupValues?.get(1)
            ?: throw Unsupported("gid unavailable")
        val groups = Regex("^Groups:\\s*(.*)$", RegexOption.MULTILINE).find(status)?.groupValues?.get(1)
            ?.trim()?.split(Regex("\\s+"))?.filter { it.isNotEmpty() }?.joinToString(",")
            ?: throw Unsupported("groups unavailable")
        val args = ArrayList<String>()
        args += File(helperStagingDir(), LIBRARY).path
        args += listOf("--rootfs", rootfs, "--cwd", "/root")
        for (mount in mounts) args += listOf("--mount", mount)
        args += listOf("--uid", uid, "--gid", gid)
        if (groups.isNotEmpty()) args += listOf("--groups", groups)
        // `su` keeps its root SELinux domain (e.g. `ksu`) after dropping uid; an
        // engine left there is hidden from the app's `hidepid` /proc mount and
        // rejects app signals. Switch back to this app's own SELinux context
        // before exec so existing ownership and stop paths reach it.
        val selinuxContext = currentSelinuxContext()
        if (selinuxContext.isNotEmpty()) args += listOf("--context", selinuxContext)
        args += "--"
        // After chroot the rootfs *is* `/`, so the command uses guest paths.
        args += "/usr/bin/env"
        args += "-i"
        args += guestEnv
        args += "/bin/sh"
        args += listOf("-c", script)

        // `su -c <string>` takes one command string: quote every argv word so the
        // helper sees the same words. Its words never contain a newline.
        val command = stageHelperSetup(nativeLibraryDir) + "exec " + args.joinToString(" ") { quote(it) }
        require('\n' !in command && '\u0000' !in command) { "chroot engine: invalid helper argument" }
        return listOf(suPath, "-c", command)
    }

    /**
     * Give this app's uid a real `/etc/passwd` entry inside rootfs so guest code
     * calling `getpwuid()` / Node `os.userInfo()` does not fail with ENOENT under
     * chroot (PRoot's `-0` hides this because it fakes uid 0).
     */
    fun ensurePasswdEntry(rootfs: File) {
        runCatching {
            val uid = AndroidProcess.myUid()
            val gid = currentAppGid() ?: uid
            val passwd = File(rootfs, "etc/passwd")
            val existing = if (passwd.isFile) passwd.readText() else ""
            val hasUid = existing.lineSequence().any { line ->
                val f = line.split(':')
                f.size >= 3 && f[2].trim().toIntOrNull() == uid
            }
            if (hasUid) return
            val suffix = (if (existing.isNotEmpty() && !existing.endsWith('\n')) "\n" else "") +
                "android_uid_$uid:x:$uid:$gid:Android App:/root:/bin/bash\n"
            passwd.appendText(suffix)
        }
    }

    private fun currentAppGid(): Int? = runCatching {
        Regex("^Gid:\\s*(\\d+)", RegexOption.MULTILINE).find(File("/proc/self/status").readText())
            ?.groupValues?.get(1)?.toIntOrNull()
    }.getOrNull()

    /** This app's own SELinux context (with its MLS categories), if readable. */
    fun currentSelinuxContext(): String = runCatching {
        File("/proc/self/attr/current").readText().trim().filter { it != '\u0000' && it != '\n' && it != '\r' }
    }.getOrDefault("")

    private fun stagedHelperPath(): String = File(helperStagingDir(), LIBRARY).path

    /**
     * Copy the bundled helper to a root-executable staging path. Uses a temp file
     * plus an atomic `mv` so an already-running helper (old engine still alive)
     * never causes `cp` to fail with ETXTBSY.
     */
    private fun stageHelperSetup(nativeLibraryDir: String): String {
        val staged = stagedHelperPath()
        val tmp = "$staged.$PROCESS_NAME_SUFFIX"
        return "cp ${quote(File(nativeLibraryDir, LIBRARY).path)} ${quote(tmp)} && " +
            "chmod 0755 ${quote(tmp)} && " +
            "mv -f ${quote(tmp)} ${quote(staged)} && "
    }

    private val PROCESS_NAME_SUFFIX: String get() = "${AndroidProcess.myPid()}.${System.nanoTime()}"

    /**
     * As root, kill every leftover chroot process rooted in [rootfs] for this
     * app's uid. This reaches orphans that an older build left in the root `su`
     * SELinux domain, which the app's own `/proc` scan cannot see or signal.
     * Returns the helper's stderr/stdout text (null if it could not run).
     */
    fun reap(rootfs: File, nativeLibraryDir: String, suPath: String = suPath()): String? {
        if (!File(nativeLibraryDir, LIBRARY).isFile || !suAvailable()) return null
        val root = rootfs.canonicalPath
        val args = listOf(
            stagedHelperPath(), "--reap", "--rootfs", root, "--uid", AndroidProcess.myUid().toString(),
        )
        val command = stageHelperSetup(nativeLibraryDir) + "exec " + args.joinToString(" ") { quote(it) }
        return try {
            val p = ProcessBuilder(suPath, "-c", command).redirectErrorStream(true).start()
            val out = StringBuilder()
            val reader = thread(isDaemon = true) {
                runCatching { p.inputStream.bufferedReader().forEachLine { if (it.isNotBlank()) out.appendLine(it) } }
            }
            val finished = p.waitFor(12, TimeUnit.SECONDS)
            if (!finished) {
                p.destroyForcibly()
                p.waitFor(2, TimeUnit.SECONDS)
                return "chroot reap timed out"
            }
            reader.join(1000)
            out.toString().trim()
        } catch (_: Exception) {
            null
        }
    }

    /**
     * As root, force-kill [pid] and its same-uid descendants. Used only as a last
     * resort when stop() has waited for its own child and it still will not exit.
     */
    fun killTree(pid: Int, nativeLibraryDir: String, suPath: String = suPath()): Boolean {
        if (pid <= 1 || !File(nativeLibraryDir, LIBRARY).isFile || !suAvailable()) return false
        val args = listOf(stagedHelperPath(), "--kill-pid", pid.toString(), "--uid", AndroidProcess.myUid().toString())
        val command = stageHelperSetup(nativeLibraryDir) + "exec " + args.joinToString(" ") { quote(it) }
        return try {
            val p = ProcessBuilder(suPath, "-c", command).redirectErrorStream(true).start()
            p.inputStream.use { it.readBytes() }
            p.waitFor(10, TimeUnit.SECONDS)
        } catch (_: Exception) {
            false
        }
    }

    private fun quote(value: String): String {
        require('\n' !in value && '\u0000' !in value) { "chroot engine: invalid helper argument" }
        return "'" + value.replace("'", "'\\''") + "'"
    }

    /** Where the helper may be copied before `su` execs it (SELinux refuses the app's lib dir). */
    fun helperStagingDir(): File = File("/data/local/tmp")

    private val ROOT_PATHS = listOf(
        "/system/bin/su", "/system/xbin/su", "/debug_ramdisk/su", "/sbin/su",
    )

    /** `su` is resolved by name on the device; absent means the feature is unavailable. */
    fun suAvailable(): Boolean = ROOT_PATHS.any { File(it).exists() }

    /**
     * Resolve the root manager's `su`. KernelSU/Magisk/APatch all ship a
     * `su` binary in one of these places; a missing one is a hard "no root".
     */
    fun suPath(): String = ROOT_PATHS.firstOrNull { File(it).exists() } ?: "su"

    fun unavailable(nativeLibraryDir: String, apiLevel: Int): String? = when {
        apiLevel < 29 -> API_TOO_OLD
        !File(nativeLibraryDir, LIBRARY).isFile -> NOT_BUNDLED
        !suAvailable() -> NO_ROOT
        else -> null
    }
}
