#!/usr/bin/env bash
set -euo pipefail

usage() {
    cat <<'EOF'
Usage: run_block_fault_experiment.sh --wal-kv <binary> --crash-worker <binary> \
    --confirm LOOP_DEVICE_ONLY [--work-dir <path>] [--acknowledged-writes <count>] \
    [--fault-mode error|flakey-error|flakey-drop] [--filesystem ext4|xfs|btrfs]

Creates a disposable sparse image, loop device, and device-mapper target. It never accepts a
real block-device path. Root and the selected filesystem's mkfs/checker tools are required.
EOF
}

wal_kv=
crash_worker=
confirmation=
work_dir=${TMPDIR:-/tmp}/wal-kv-block-fault-$$
acknowledged_writes=32
fault_mode=error
filesystem=ext4

while (($# != 0)); do
    case "$1" in
        --wal-kv)
            wal_kv=${2:?--wal-kv requires a path}
            shift 2
            ;;
        --crash-worker)
            crash_worker=${2:?--crash-worker requires a path}
            shift 2
            ;;
        --confirm)
            confirmation=${2:?--confirm requires LOOP_DEVICE_ONLY}
            shift 2
            ;;
        --work-dir)
            work_dir=${2:?--work-dir requires a path}
            shift 2
            ;;
        --acknowledged-writes)
            acknowledged_writes=${2:?--acknowledged-writes requires a count}
            shift 2
            ;;
        --fault-mode)
            fault_mode=${2:?--fault-mode requires a value}
            shift 2
            ;;
        --filesystem)
            filesystem=${2:?--filesystem requires a value}
            shift 2
            ;;
        --help|-h)
            usage
            exit 0
            ;;
        *)
            echo "unknown argument: $1" >&2
            usage >&2
            exit 2
            ;;
    esac
done

if [[ $confirmation != LOOP_DEVICE_ONLY ]]; then
    echo "refusing to run without --confirm LOOP_DEVICE_ONLY" >&2
    exit 2
fi
if [[ ${EUID} -ne 0 ]]; then
    echo "this experiment requires root" >&2
    exit 2
fi
if [[ ! -x $wal_kv || ! -x $crash_worker ]]; then
    echo "--wal-kv and --crash-worker must name executable files" >&2
    exit 2
fi
if [[ ! $acknowledged_writes =~ ^[1-9][0-9]*$ ]] || ((acknowledged_writes > 100000)); then
    echo "--acknowledged-writes must be in [1, 100000]" >&2
    exit 2
fi
case "$fault_mode" in
    error|flakey-error|flakey-drop) ;;
    *)
        echo "--fault-mode must be error, flakey-error, or flakey-drop" >&2
        exit 2
        ;;
esac
case "$filesystem" in
    ext4|xfs|btrfs) ;;
    *)
        echo "--filesystem must be ext4, xfs, or btrfs" >&2
        exit 2
        ;;
esac
case "$work_dir" in
    /|/dev|/dev/*|/sys|/sys/*|/proc|/proc/*)
        echo "unsafe --work-dir: $work_dir" >&2
        exit 2
        ;;
esac

required_commands=(losetup dmsetup blockdev mount umount truncate timeout od tr tee stat cp
                   python3 sync)
case "$filesystem" in
    ext4) required_commands+=(mkfs.ext4 e2fsck) ;;
    xfs) required_commands+=(mkfs.xfs xfs_repair) ;;
    btrfs) required_commands+=(mkfs.btrfs btrfs) ;;
esac
for command in "${required_commands[@]}"; do
    command -v "$command" >/dev/null || {
        echo "required command is missing: $command" >&2
        exit 2
    }
done

if [[ -e $work_dir ]]; then
    echo "--work-dir must not already exist: $work_dir" >&2
    exit 2
fi
mkdir -m 0700 -- "$work_dir"
image=$work_dir/device.img
mount_dir=$work_dir/mnt
command_fifo=$work_dir/commands.fifo
ack_fifo=$work_dir/acks.fifo
worker_log=$work_dir/worker.log
mapper_name=wal_kv_fault_$$
mapper_path=/dev/mapper/$mapper_name
loop_device=
worker_pid=
mounted=false
mapper_created=false

cleanup() {
    set +e
    exec 3<&-
    exec 5>&-
    if [[ -n $worker_pid ]]; then
        kill "$worker_pid" 2>/dev/null
        wait "$worker_pid" 2>/dev/null
    fi
    if [[ $mounted == true ]]; then
        umount "$mount_dir"
    fi
    if [[ $mapper_created == true ]]; then
        dmsetup remove --retry "$mapper_name"
    fi
    if [[ -n $loop_device ]]; then
        losetup -d "$loop_device"
    fi
}
trap cleanup EXIT INT TERM

ascii_hex() {
    printf '%s' "$1" | od -An -v -tx1 | tr -d ' \n'
}

make_filesystem() {
    case "$filesystem" in
        ext4) mkfs.ext4 -q -F "$mapper_path" ;;
        xfs) mkfs.xfs -q -f "$mapper_path" ;;
        btrfs) mkfs.btrfs -q -f "$mapper_path" ;;
    esac
}

mount_filesystem() {
    case "$filesystem" in
        ext4) mount -o data=ordered "$mapper_path" "$mount_dir" ;;
        xfs) mount "$mapper_path" "$mount_dir" ;;
        btrfs) mount -o flushoncommit "$mapper_path" "$mount_dir" ;;
    esac
}

check_filesystem() {
    local status=0
    set +e
    case "$filesystem" in
        ext4) e2fsck -f -y "$mapper_path" >"$work_dir/filesystem-check.log" 2>&1 ;;
        xfs) xfs_repair "$mapper_path" >"$work_dir/filesystem-check.log" 2>&1 ;;
        btrfs) btrfs check --readonly "$mapper_path" >"$work_dir/filesystem-check.log" 2>&1 ;;
    esac
    status=$?
    set -e
    if [[ $filesystem == ext4 ]]; then
        if ((status > 2)); then
            echo "e2fsck failed with status $status" >&2
            return 1
        fi
    elif ((status != 0)); then
        echo "$filesystem consistency check failed with status $status" >&2
        return 1
    fi
}

truncate -s 512M "$image"
loop_device=$(losetup --find --show "$image")
sectors=$(blockdev --getsz "$loop_device")
linear_table="0 $sectors linear $loop_device 0"
case "$fault_mode" in
    error) fault_table="0 $sectors error" ;;
    flakey-error) fault_table="0 $sectors flakey $loop_device 0 0 3600 1 error_writes" ;;
    flakey-drop) fault_table="0 $sectors flakey $loop_device 0 0 3600 1 drop_writes" ;;
esac
printf '%s\n' "$linear_table" | dmsetup create "$mapper_name"
mapper_created=true
make_filesystem
mkdir -p "$mount_dir"
mount_filesystem
mounted=true

cat >"$work_dir/experiment.env" <<EOF
fault_mode=$fault_mode
filesystem=$filesystem
acknowledged_writes=$acknowledged_writes
loop_device=$loop_device
mapper_name=$mapper_name
sectors=$sectors
EOF

database=$mount_dir/database
"$wal_kv" --db "$database" put stable-key stable-value

mkfifo "$command_fifo"
mkfifo "$ack_fifo"

set +e
timeout --signal=KILL 30s "$crash_worker" --db "$database" --commands "$command_fifo" \
    --ack-fd 4 4>"$ack_fifo" >"$worker_log" 2>&1 &
worker_pid=$!
set -e
exec 3<"$ack_fifo"
exec 5>"$command_fifo"

acknowledged_uuid=
acknowledged_generation=
previous_sequence=0
for ((index = 0; index < acknowledged_writes; ++index)); do
    printf -v key 'key-%08d' "$index"
    printf -v value 'value-%08d' "$index"
    printf 'put %s %s\n' "$(ascii_hex "$key")" "$(ascii_hex "$value")" >&5
    if ! IFS= read -r acknowledgement <&3; then
        echo "worker exited before the requested acknowledgement boundary" >&2
        wait "$worker_pid" || true
        exit 1
    fi
    read -r operation_id operation acknowledged_key extra <<<"$acknowledgement"
    printf -v expected_key 'key-%08d' "$index"
    expected_key_hex=$(ascii_hex "$expected_key")
    IFS=: read -r operation_uuid operation_generation operation_sequence operation_extra \
        <<<"$operation_id"
    if [[ ! $operation_uuid =~ ^[0-9a-f]{32}$ ||
          ! $operation_generation =~ ^[1-9][0-9]*$ ||
          ! $operation_sequence =~ ^[1-9][0-9]*$ ||
          -n ${operation_extra:-} ||
          $operation != PUT || $acknowledged_key != "$expected_key_hex" ||
          -n ${extra:-} ]]; then
        echo "unexpected acknowledgement at index $index: $acknowledgement" >&2
        exit 1
    fi
    if [[ -z $acknowledged_uuid ]]; then
        acknowledged_uuid=$operation_uuid
        acknowledged_generation=$operation_generation
    elif [[ $operation_uuid != "$acknowledged_uuid" ||
            $operation_generation != "$acknowledged_generation" ]]; then
        echo "operation identity changed within one writer stream: $acknowledgement" >&2
        exit 1
    fi
    if ((operation_sequence <= previous_sequence)); then
        echo "operation sequence is not strictly increasing: $acknowledgement" >&2
        exit 1
    fi
    previous_sequence=$operation_sequence
    printf '%s\n' "$acknowledgement" >>"$work_dir/acknowledged.log"
done

active_segments=("$database"/g*-s*.wal)
if ((${#active_segments[@]} != 1)) || [[ ! -f ${active_segments[0]} ]]; then
    echo "the bounded experiment expected exactly one active WAL segment" >&2
    exit 1
fi
pre_fault_segment=${active_segments[0]}
pre_fault_size=$(stat -c %s -- "$pre_fault_segment")
printf 'pre_fault_segment=%s\npre_fault_size=%s\n' \
    "$(basename -- "$pre_fault_segment")" "$pre_fault_size" >>"$work_dir/experiment.env"

dmsetup suspend --noflush "$mapper_name"
printf '%s\n' "$fault_table" | dmsetup load "$mapper_name"
dmsetup resume "$mapper_name"
printf 'put %s %s\n' "$(ascii_hex fault-key)" "$(ascii_hex fault-value)" >&5
exec 5>&-
set +e
wait "$worker_pid"
worker_status=$?
set -e
worker_pid=

if [[ $fault_mode == flakey-drop ]]; then
    if ((worker_status != 0)); then
        echo "flakey-drop worker failed with status $worker_status" >&2
        exit 1
    fi
    if ! IFS= read -r post_fault_ack <&3; then
        echo "flakey-drop did not produce the expected post-fault acknowledgement" >&2
        exit 1
    fi
    read -r post_fault_id post_fault_operation post_fault_key post_fault_extra \
        <<<"$post_fault_ack"
    IFS=: read -r post_fault_uuid post_fault_generation post_fault_sequence post_fault_id_extra \
        <<<"$post_fault_id"
    if [[ ! $post_fault_uuid =~ ^[0-9a-f]{32}$ ||
          ! $post_fault_generation =~ ^[1-9][0-9]*$ ||
          ! $post_fault_sequence =~ ^[1-9][0-9]*$ ||
          -n ${post_fault_id_extra:-} ||
          $post_fault_uuid != "$acknowledged_uuid" ||
          $post_fault_generation != "$acknowledged_generation" ||
          $post_fault_sequence -le $previous_sequence ||
          $post_fault_operation != PUT ||
          $post_fault_key != "$(ascii_hex fault-key)" ||
          -n ${post_fault_extra:-} ]]; then
        echo "invalid post-fault acknowledgement: $post_fault_ack" >&2
        exit 1
    fi
    printf '%s\n' "$post_fault_ack" >"$work_dir/post-fault-acknowledgement.log"
else
    if ((worker_status == 0)); then
        echo "$fault_mode did not fail the post-fault write" >&2
        exit 1
    fi
    if ((worker_status == 124 || worker_status == 137)); then
        echo "$fault_mode worker timed out instead of observing an I/O error" >&2
        exit 1
    fi
fi
printf 'worker_status=%s\n' "$worker_status" >>"$work_dir/experiment.env"

dmsetup suspend --noflush "$mapper_name"
printf '%s\n' "$linear_table" | dmsetup load "$mapper_name"
dmsetup resume "$mapper_name"

umount "$mount_dir"
mounted=false
check_filesystem
mount_filesystem
mounted=true

set +e
"$wal_kv" --db "$database" verify 2>&1 | tee "$work_dir/verify.log"
verify_status=${PIPESTATUS[0]}
set -e
if ((verify_status != 0)); then
    if [[ $fault_mode == flakey-drop ]]; then
        printf 'verification_result=unrecoverable_after_device_false_ack\n' \
            >>"$work_dir/experiment.env"
        echo "experiment completed with expected false-ack durability loss; evidence retained in $work_dir"
        exit 0
    fi
    python3 - "$work_dir/verify.log" "$(basename -- "$pre_fault_segment")" \
        "$pre_fault_size" <<'PY'
import re
import sys

text = open(sys.argv[1], encoding="utf-8").read()
if "kind=corruption" not in text:
    raise SystemExit("fault verification failed for a reason other than corruption")
match = re.search(r"\[file=([^ ]+)(?: offset=(\d+))?\]", text)
if not match or match.group(1) != sys.argv[2]:
    raise SystemExit("corruption is not in the active segment used for fault injection")
offset = int(match.group(2)) if match.group(2) is not None else None
boundary = int(sys.argv[3])
if offset is None or offset < boundary:
    raise SystemExit("corruption reaches data before the acknowledged write boundary")
PY
    cp --sparse=always -- "$pre_fault_segment" "$work_dir/faulty-active-segment.wal"
    truncate -s "$pre_fault_size" -- "$pre_fault_segment"
    sync -f "$pre_fault_segment"
    printf 'verification_result=detected_unconfirmed_tail_corruption\n' \
        >>"$work_dir/experiment.env"
    printf 'recovery_action=external_truncate_to_acknowledged_boundary\n' \
        >>"$work_dir/experiment.env"
    "$wal_kv" --db "$database" verify | tee "$work_dir/verify-after-truncate.log"
else
    printf 'verification_result=clean_after_fault\n' >>"$work_dir/experiment.env"
fi

if [[ $fault_mode == flakey-drop ]]; then
    lost_values=0
    set +e
    recovered_stable=$("$wal_kv" --db "$database" get stable-key 2>/dev/null)
    stable_status=$?
    set -e
    if ((stable_status != 0)) || [[ $recovered_stable != stable-value ]]; then
        ((++lost_values))
    fi
    for ((index = 0; index < acknowledged_writes; ++index)); do
        printf -v key 'key-%08d' "$index"
        printf -v expected_value 'value-%08d' "$index"
        set +e
        recovered_value=$("$wal_kv" --db "$database" get "$key" 2>/dev/null)
        get_status=$?
        set -e
        if ((get_status != 0)) || [[ $recovered_value != "$expected_value" ]]; then
            ((++lost_values))
        fi
    done
    printf 'false_ack_lost_pre_fault_values=%s\n' "$lost_values" \
        >>"$work_dir/experiment.env"
    echo "experiment completed with device false-ack outcome; evidence retained in $work_dir"
    exit 0
fi

"$wal_kv" --db "$database" get stable-key >"$work_dir/stable-value"
if [[ $(<"$work_dir/stable-value") != stable-value ]]; then
    echo "stable acknowledged value was not recovered" >&2
    exit 1
fi

for ((index = 0; index < acknowledged_writes; ++index)); do
    printf -v key 'key-%08d' "$index"
    printf -v expected_value 'value-%08d' "$index"
    recovered_value=$("$wal_kv" --db "$database" get "$key")
    if [[ $recovered_value != "$expected_value" ]]; then
        echo "acknowledged value was not recovered for $key" >&2
        exit 1
    fi
done

echo "experiment completed; evidence retained in $work_dir"
