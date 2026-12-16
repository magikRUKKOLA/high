#!/bin/bash

###############################################################################
# Debian VM Setup Script for QEMU (KVM-Aware Version)
###############################################################################

set -e

# Configuration Variables
VM_NAME="${VM_NAME:-debian-vm}"
ISO_PATH="${ISO_PATH:-./debian-12.0.0-amd64-netinst.iso}"
DISK_SIZE="${DISK_SIZE:-20G}"
DISK_PATH="./${VM_NAME}.qcow2"
RAM_SIZE="${RAM_SIZE:-2048}"
CPU_CORES="${CPU_CORES:-2}"
NETWORK_TYPE="${NETWORK_TYPE:-user}"
SSH_PORT="${SSH_PORT:-2222}"
VNC_PORT="${VNC_PORT:-5911}"
LLAMA_PORT="${LLAMA_PORT:-8042}"

# Colors
RED='\033[0;31m'
GREEN='\033[0;32m'
YELLOW='\033[1;33m'
NC='\033[0m'

log_info() { echo -e "${GREEN}[INFO]${NC} $1"; }
log_warn() { echo -e "${YELLOW}[WARN]${NC} $1"; }
log_error() { echo -e "${RED}[ERROR]${NC} $1"; }

# Check KVM availability
check_kvm() {
    if [ -e /dev/kvm ] && lsmod | grep -q kvm; then
        CPU_MODEL="host"
        ACCELERATOR="kvm"
        log_info "KVM is available - using hardware acceleration"
    else
        CPU_MODEL="qemu64"
        ACCELERATOR="tcg"
        log_warn "KVM not available - using software emulation (slower)"
        log_warn "For better performance, install KVM: sudo apt install qemu-kvm"
    fi
}

create_disk() {
    log_info "Creating virtual disk ($DISK_SIZE)..."
    qemu-img create -f qcow2 "$DISK_PATH" "$DISK_SIZE"
}

start_installation() {
    log_info "Starting VM for installation..."
    
    qemu-system-x86_64 \
        -m "$RAM_SIZE" \
        -cpu "$CPU_MODEL" \
        -accel "$ACCELERATOR" \
        -smp "$CPU_CORES" \
        -hda "$DISK_PATH" \
        -cdrom "$ISO_PATH" \
        -boot d \
        -netdev "$NETWORK_TYPE,id=net0" \
        -device virtio-net-pci,netdev=net0 \
        -vnc :$((VNC_PORT - 5900)) \
        -daemonize \
        -pidfile "./${VM_NAME}.pid"
    
    log_info "VM started successfully!"
    log_info "VNC Server: localhost:$VNC_PORT"
    log_info "Connect with: vncviewer localhost:$VNC_PORT"
}

start_vm() {
    log_info "Starting VM in normal mode..."
    
    qemu-system-x86_64 \
        -m "$RAM_SIZE" \
        -cpu "$CPU_MODEL" \
        -accel "$ACCELERATOR" \
        -smp "$CPU_CORES" \
        -hda "$DISK_PATH" \
        -boot c \
        -netdev user,id=net0,hostfwd=tcp::${SSH_PORT}-:22 \
        -device virtio-net-pci,netdev=net0 \
        -vnc :$((VNC_PORT - 5900)) \
        -daemonize \
        -pidfile "./${VM_NAME}.pid"
    
    log_info "VM started successfully!"
    log_info "SSH: ssh -p $SSH_PORT debian@localhost"
    log_info "VNC: localhost:$VNC_PORT"
}

stop_vm() {
    log_info "Stopping VM..."
    if [ -f "./${VM_NAME}.pid" ]; then
        kill $(cat "./${VM_NAME}.pid") 2>/dev/null || true
        rm -f "./${VM_NAME}.pid"
        log_info "VM stopped."
    else
        log_warn "No PID file found."
    fi
}

show_status() {
    if [ -f "./${VM_NAME}.pid" ]; then
        PID=$(cat "./${VM_NAME}.pid")
        if kill -0 "$PID" 2>/dev/null; then
            log_info "VM is running (PID: $PID)"
            log_info "Accelerator: $ACCELERATOR"
            log_info "CPU Model: $CPU_MODEL"
        else
            log_warn "VM process not found."
            rm -f "./${VM_NAME}.pid"
        fi
    else
        log_info "VM is not running."
    fi
}

show_help() {
    cat << EOF
Debian VM Setup Script for QEMU (KVM-Aware)

Usage: $0 [command]

Commands:
    setup       Create disk and start installation
    start       Start VM in normal mode
    stop        Stop the running VM
    status      Show VM status
    check       Check KVM availability
    help        Show this help

Environment Variables:
    VM_NAME     VM name (default: debian-vm)
    ISO_PATH    Path to Debian ISO
    DISK_SIZE   Disk size (default: 20G)
    RAM_SIZE    RAM in MB (default: 2048)
    CPU_CORES   Number of CPU cores (default: 2)

EOF
}

check_kvm_status() {
    echo "=== KVM Status Check ==="
    echo ""
    
    # Check CPU virtualization support
    if egrep -c '(vmx|svm)' /proc/cpuinfo > /dev/null; then
        log_info "CPU supports hardware virtualization"
    else
        log_error "CPU does NOT support hardware virtualization"
    fi
    
    # Check KVM modules
    if lsmod | grep -q kvm; then
        log_info "KVM modules are loaded"
    else
        log_warn "KVM modules are NOT loaded"
        echo "Load with: sudo modprobe kvm"
    fi
    
    # Check /dev/kvm
    if [ -e /dev/kvm ]; then
        log_info "/dev/kvm exists"
    else
        log_warn "/dev/kvm does NOT exist"
    fi
    
    # Check user groups
    if groups | grep -q kvm; then
        log_info "User is in kvm group"
    else
        log_warn "User is NOT in kvm group"
        echo "Add with: sudo adduser \$USER kvm"
    fi
    
    echo ""
    echo "=== Recommendations ==="
    if [ ! -e /dev/kvm ] || ! lsmod | grep -q kvm; then
        echo "Install KVM: sudo apt install qemu-kvm"
        echo "Load modules: sudo modprobe kvm"
        echo "Add user: sudo adduser \$USER kvm"
        echo "Then logout and login again"
    else
        log_info "KVM is properly configured!"
    fi
}

# Main
case "${1:-setup}" in
    setup)
        check_kvm
        if [ ! -f "$ISO_PATH" ]; then
            log_error "ISO file not found: $ISO_PATH"
            exit 1
        fi
        if [ -f "$DISK_PATH" ]; then
            log_warn "Disk exists. Overwrite?"
            read -p "(y/n): " confirm
            [ "$confirm" = "y" ] && rm -f "$DISK_PATH" || exit 0
        fi
        create_disk
        start_installation
        ;;
    start)
        check_kvm
        [ ! -f "$DISK_PATH" ] && log_error "Disk not found. Run setup first." && exit 1
        start_vm
        ;;
    stop)
        stop_vm
        ;;
    status)
        check_kvm
        show_status
        ;;
    check)
        check_kvm_status
        ;;
    help|--help|-h)
        show_help
        ;;
    *)
        log_error "Unknown command: $1"
        show_help
        exit 1
        ;;
esac

exit 0
