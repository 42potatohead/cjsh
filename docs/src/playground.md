# Playground

Try cjsh in a temporary Linux session. Select the terminal. Press ++arrow-up++ for an example or type your own command.

<link rel="stylesheet" href="../assets/playground/xterm.css">
<div class="playground">
  <div class="screen"></div>
  <div class="session">
    <output>Starting Linux and cjsh…</output>
    <button type="button">Restart</button>
  </div>
</div>
<script type="module" src="../assets/playground.js"></script>

## Try a pipeline

Press ++arrow-up++ to recall `ls | grep '[.]sh$'`. Press ++enter++ to list the shell scripts.

Press ++ctrl+r++ and type `404` to find this example in the [history](how-to/using-cjsh.md#history).
Press ++tab++ to edit it or ++enter++ to run it.

```sh
grep '^404' logs/requests.log | cut -d' ' -f2 | sort | uniq -c
```

The pipeline counts requests for each missing page. It finds two requests for `/guide` and one for `/favicon.ico`.

## Run a script

Type `cat he` and press ++tab++ to complete the filename. Run these commands to read the script and save its output.

```sh
cat hello.sh
./hello.sh > greetings.txt
cat greetings.txt
```

Use `help` to list the shell [builtins](reference/builtins.md). Run `busybox --list` to see the other commands.

## How it works

The [v86 emulator](https://github.com/copy/v86) runs Linux, cjsh and BusyBox in your browser.
The playground uses the development branch of cjsh. It can differ from the latest release.

- The guest has no network connection or access to your computer's files.
- **Restart** and a page reload discard your changes and restore the examples.
- Use a [local installation](how-to/quick-start.md) for Git or other programs outside the guest.

### Source and licenses

The following downloads include the source and configuration for the guest.
See the [build instructions](https://github.com/cjshell/cjsh/tree/master/.github/scripts/playground) for each component.

- Linux 6.18.71 — [kernel source and configuration](assets/playground/runtime/linux-source.tar.xz)
- BusyBox 1.38.0 — [source](assets/playground/runtime/busybox-1.38.0.tar.bz2), [configuration](assets/playground/runtime/busybox.config), [license](assets/playground/runtime/busybox-LICENSE)
- SeaBIOS 1.16.2 — [source and licenses](assets/playground/runtime/seabios-1.16.2.tar.gz), [configuration](assets/playground/runtime/seabios.config)
- v86 — [BSD license](assets/playground/runtime/v86-LICENSE), [MIT notices](assets/playground/runtime/v86-MIT)
