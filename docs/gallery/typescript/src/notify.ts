interface Channel {
    send(): void;
}

class Email implements Channel {
    send(): void {}
}

function notify(channel: Channel): void {
    channel.send();
}
