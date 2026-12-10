declare namespace LegacyBle {
    //% shim=LegacyBle::start
    function start(): number;
    //% shim=LegacyBle::command
    function command(slot: number): number;
    //% shim=LegacyBle::takeTone
    function takeTone(): number;
    //% shim=LegacyBle::playTone
    function playTone(freq: number, ms: number): void;
    //% shim=LegacyBle::publish
    function publish(frame: Buffer): void;
}
