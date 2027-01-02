# El selector de archivos de Aurora en los programas Tk (Tcl, Python/tkinter, Perl, R...).
#
# Tk carga su biblioteca de donde diga TK_LIBRARY (aurora-run lo apunta a esta carpeta).
# Este tk.tcl busca la de verdad como lo haría Tk, la carga y pone el selector de Aurora en
# tk_getOpenFile, tk_getSaveFile y tk_chooseDirectory. Así vale para cualquier versión de Tk.

apply {{} {
    global env tk_library tk_version tk_patchLevel
    set mine $env(TK_LIBRARY)
    unset env(TK_LIBRARY)
    set tk_library {}
    set code [catch {tcl_findLibrary tk $tk_version $tk_patchLevel tk.tcl TK_LIBRARY tk_library} msg opts]
    set env(TK_LIBRARY) $mine
    return -options $opts $msg
}}

namespace eval ::aurora::fd {
    variable n 0
}

# Lanza el selector y espera sin parar la app. Devuelve {código {clave valor...}}.
proc ::aurora::fd::run {req} {
    variable n
    variable out
    variable done
    set id [incr n]
    set exe /usr/libexec/aurora-portal
    catch {set exe $::env(AURORA_PORTAL)}
    set f [open |[list $exe --selector 2>/dev/null] r+]
    fconfigure $f -encoding utf-8 -translation lf -blocking 1
    foreach {k v} $req {
        puts -nonewline $f "$k=[string map [list \0 {}] $v]\0"
    }
    flush $f
    chan close $f write
    fconfigure $f -blocking 0
    set out($id) {}
    fileevent $f readable [list ::aurora::fd::more $f $id]
    vwait ::aurora::fd::done($id)
    set code $done($id)
    set ans {}
    foreach r [split $out($id) \0] {
        if {[set i [string first = $r]] > 0} {
            lappend ans [string range $r 0 $i-1] [string range $r $i+1 end]
        }
    }
    unset out($id) done($id)
    return [list $code $ans]
}

proc ::aurora::fd::more {f id} {
    variable out
    variable done
    append out($id) [read $f]
    if {[eof $f]} {
        fconfigure $f -blocking 1
        set code 0
        if {[catch {close $f} msg opts]} {
            set ec [dict get $opts -errorcode]
            set code [expr {[lindex $ec 0] eq "CHILDSTATUS" ? [lindex $ec 2] : 2}]
        }
        set done($id) $code
    }
}

proc ::aurora::fd::dialog {kind orig args} {
    array set o {-parent . -title {} -initialdir {} -initialfile {} -filetypes {} -multiple 0
        -defaultextension {} -typevariable {} -message {} -mustexist 0 -confirmoverwrite 1 -command {}}
    foreach {k v} $args {
        # Tk admite las opciones abreviadas; las que no conoce las rechaza él mismo.
        set m [array names o $k*]
        if {[info exists o($k)]} {set m [list $k]}
        if {[llength $m] != 1 || [llength $args] % 2} {return [uplevel #0 [list $orig {*}$args]]}
        set o([lindex $m 0]) $v
    }
    if {![winfo exists $o(-parent)]} {return [uplevel #0 [list $orig {*}$args]]}
    set req [list title $o(-title)]
    if {[winfo ismapped $o(-parent)]} {
        lappend req parent x11:[string range [wm frame [winfo toplevel $o(-parent)]] 2 end]
    }
    switch $kind {
        save   {lappend req save 1}
        folder {lappend req folder 1}
        open   {if {[string is true -strict $o(-multiple)]} {lappend req multi 1}}
    }
    set dir $o(-initialdir)
    set name $o(-initialfile)
    if {$name ne {} && [file pathtype $name] eq "absolute"} {
        set dir [file dirname $name]
        set name [file tail $name]
    }
    if {$dir eq {} || ![file isdirectory $dir]} {set dir [pwd]}
    lappend req dir [file normalize $dir] name $name
    # {{Nombre} {.ext ...} {tipos de Mac}}: el mismo nombre repetido es un solo tipo.
    set names {}
    foreach t $o(-filetypes) {
        set globs {}
        foreach e [lindex $t 1] {
            if {$e eq "*"} {lappend globs *} elseif {$e eq {}} {lappend globs *} \
            elseif {[string match .* $e]} {lappend globs *$e} \
            elseif {[string match {*[*?]*} $e]} {lappend globs $e} else {lappend globs *.$e}
        }
        set t0 [lindex $t 0]
        if {$t0 ni $names} {lappend names $t0}
        lappend g($t0) {*}$globs
    }
    set i 0
    foreach t0 $names {
        lappend req filter $t0\x1f[join $g($t0) {;}]
        if {$o(-typevariable) ne {}} {
            upvar #0 $o(-typevariable) tv
            if {[info exists tv] && $tv eq $t0} {lappend req current $i}
        }
        incr i
    }
    if {[catch {run $req} res] || [lindex $res 0] > 1} {
        return [uplevel #0 [list $orig {*}$args]]
    }
    set files {}
    if {[lindex $res 0] == 0} {
        foreach {k v} [lindex $res 1] {
            if {$k eq "file"} {
                if {$kind eq "save" && $o(-defaultextension) ne {} && [file extension $v] eq {}} {
                    append v .[string trimleft $o(-defaultextension) .]
                }
                lappend files $v
            } elseif {$k eq "filter" && $o(-typevariable) ne {}} {
                upvar #0 $o(-typevariable) tv
                set tv [lindex $names $v]
            }
        }
    }
    if {![string is true -strict $o(-multiple)] || $kind ne "open"} {set files [lindex $files 0]}
    if {$o(-command) ne {}} {uplevel #0 [list {*}$o(-command) $files]}
    return $files
}

apply {{} {
    foreach {cmd kind} {tk_getOpenFile open tk_getSaveFile save tk_chooseDirectory folder} {
        if {[llength [info commands ::$cmd]]} {
            rename ::$cmd ::aurora::fd::orig_$cmd
            proc ::$cmd args "::aurora::fd::dialog $kind ::aurora::fd::orig_$cmd {*}\$args"
        }
    }
}}
